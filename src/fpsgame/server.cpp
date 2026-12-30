#include "game.h"
#include "diaglog.h"
#include <map>
#include <string>
#include "auth.h"

// --- RPG: Shattered Shield persistence (milestone steps 1+2, additive; see src/rpg) ---
#include "rpg/rpg.h"
#include "rpg/events.h"
#include "rpg/systems.h"
#include "rpg/abilities.h"
#include "rpg/stats.h"
#include "rpg/crafting.h"
#include "rpg/navmesh.h"
#include "rpg/envdamage.h" // breath/drowning + fall damage tuning (Dec 26)
#include "bgmapsync.h" // BG map auto-sync bundle (protocol 289, Dec 29)

#ifdef SERVER
#include "server/lua.h"
#endif

namespace game
{
#ifdef STANDALONE
    SVAR(demodir, "resources/demos");
#else
    SVAR(demodir, "demos");
#endif

    const char *buyablesnames[BA_NUM] = { "ammo", "dammo", "health", "dhealth", "garmour", "yarmour", "quad", "dquad", "support", "dsupport", "damage", "extralife", "rquad" };
    const int buyablesprices[BA_NUM] = { 500, 900, 500, 900, 600, 1000, 1000, 1800, 2000, 3600, 600, 4000, 1500 };

#ifdef CLIENT
    void parseoptions(vector<const char *> &args)
    {
        loopv(args)
            if(!game::clientoption(args[i]))
            if(!server::serveroption(args[i]))
                conoutf(CON_ERROR, "unknown command-line option: %s", args[i]);
    }
#endif
    const char *gameident() { return "fps"; }
}

#ifdef STANDALONE
extern bool haveworldoctree(); // worldio_server.cpp (global); load check below
#endif
namespace server
{
    using game::demodir;

    struct server_entity            // server side version of "entity" type
    {
        int type;
        int spawntime;
        char spawned;
    };

    static const int DEATHMILLIS = 300;

    // Battlegrounds queue/match state (v0.1.40, Slices 2+3).
    // Load balancing (Ed, Dec 13, 2026): queues are a list, not one
    // global queue. A queue forms per mode/map selection, reserves an
    // idle instance from the pool as soon as it forms (the instance
    // loads that mode/map while the countdown runs), and redirects its
    // members at queue end. A different mode forms its own queue and
    // reserves another instance; a queue that fills (bg_bot_teamsize*2
    // humans) closes early and the next joiner of that mode forms a
    // new queue on another instance. If no instance is idle the queue
    // keeps retrying (forming, then waiting) instead of dissolving.
    struct bg_queue
    {
        int mode;                  // gamemode (7/17/18)
        int until;                 // totalmillis queue-end deadline
        vector<int> members;       // clientnums
        bool waiting;              // countdown over, no instance yet
        int wait_until;            // give up waiting at this totalmillis
        int reserve_id;            // reserved instance id (0 = none)
        std::string reserve_ip;    // reserved instance address
        int reserve_port;
        int reserve_retry;         // next reservation attempt (totalmillis)
        int overlay_refresh;       // next waiting-overlay refresh
        bool wait_notified;
        bg_queue(int m, int u) : mode(m), until(u), waiting(false), wait_until(0),
            reserve_id(0), reserve_port(0), reserve_retry(0), overlay_refresh(0),
            wait_notified(false) {}
    };
    static vector<bg_queue *> bg_queues;
    static bg_queue *bg_reserve_for = NULL; // queue with a reservation request in flight
    static int bg_reserve_until = 0;        // Lua answer deadline for that request
    static vector<int> bg_release_pending;  // instance ids to hand back to the pool
    static int bg_release_until = 0;        // Lua ack deadline for the raised release
    static bool bg_botfilled = false;    // BOTS SLICE hook point
    static vector<int> bg_bots;          // clientnums of battleground bots (Slice 3)
    VAR(bg_bot_teamsize, 1, 10, 10);      // players per team a full game targets (10v10 standard, Ed Nov 6)
    static bool bg_match_active = false; // a match is running
    static std::map<std::string, int> bg_pending; // pending Embers per character name; declared here because changemap() clears it (defined here, used below)
    static std::map<std::string, int> bg_match_embers; // scoreboard: real Embers earned this match (pending kills + win), survives banking
    static int bg_stats_lastsync = 0;
    static void bg_stats_sync(bool force = false); // protocol 288 scoreboard lines, defined with bg_result_add
    // Step E (Dec 8): match results for the master. On an instance the
    // Embers are NOT banked locally: the instance's rpg.db is a stale
    // copy of the world's, and the instance must never write RPG world
    // state. Instead the per-player earnings are recorded here at match
    // end (bg_pending_bank / bg_grantwin), checkintermission finalises
    // winner/scores, and the instance's Lua reports the JSON to the
    // master; the WORLD then banks the Embers into its authoritative
    // rpg.db (bg_bank_embers) and marks the result applied.
    struct bg_result_player { string name; int team; int embers; bool won; };
    static vector<bg_result_player> bg_match_results;
    static int bg_match_winner = 0;
    static int bg_match_score1 = 0, bg_match_score2 = 0;
    static int bg_match_ended_at = 0; // unix time, set once at match end
    static bool bg_match_results_ready = false;
    static void bg_result_add(const char *name, int team, int embers, bool won);
    static void bg_deletebots(); // defined with bg_fillbots below; changemap() calls it
    void changemap(const char *s, int mode); // defined below; serverinit() calls it for the startup map
    static void rpg_clearambients(); // defined with the ambient spawner below; changemap() calls it
    static void rpg_patrolreset(); // NPC patrol (Dec 16): defined with the talk sessions; changemap() calls it
    static void rpg_patroltick();  // NPC patrol (Dec 16): serverupdate() calls it
    static void rpg_env_loadmapwater(); // breath/fall (Dec 26): parse terrainwater from map cfg; loaditems() calls it
    static void rpg_env_tick();    // breath/drowning tick; serverupdate() calls it
    // Gathering/mining (Dec 29, protocol 291): defined with the inventory
    // ops below; changemap/cast/talk/disconnect hook these.
    static void rpg_gather_mapchange(const char *mapname);
    static void rpg_gather_stop(clientinfo *cq, int clientnum, const char *reason, bool notice);
    static void rpg_gather_syncworld(clientinfo *cq);
    static void rpg_gathertick();
    static void rpg_env_postrack(clientinfo *cp, const vec &pos, int physstate); // fall tracking; N_POS handler calls it
    static void rpg_aoetick(); // Magi AoE (Nov 29): tick live AoEs (delayed bursts + zones); defined before rpg_cast
    static void rpg_purgeaoes(); // Magi AoE (Nov 29): end + clear all AoEs (changemap / intermission); defined before rpg_cast
    static void bg_grantwin(int winnerteam); // Embers win reward, defined above checkintermission
    static void rpg_sendvwep(clientinfo *cq); // defined with the RPG equip handlers below
    static void rpg_sendarmor(clientinfo *cq); // defined with the RPG equip handlers below
    // --- Battlegrounds: KOTH/TFF capture points (Nov 6) ---
    // Shared state + prototypes. The point tables and logic live with
    // the point system below (before bg_queue_join); they are declared
    // here because checkintermission, changemap and the kill handler
    // (all above that block) use them.
    static int bg_hold_ms[2] = { 0, 0 }; // KOTH: accumulated hold time per team (ms)
    static int bg_score[2] = { 0, 0 };   // TFF: points per team
    static int bg_winner = 0;            // set by bg_win, read by checkintermission
    static int bg_pending_winner = 0;    // deferred TFF kill-win (v0.1.68 fix): set in dodamage(), fired in bg_points_tick()
    static int bg_point_team_score(int mode, int team); // KOTH hold seconds / TFF points
    static void bg_points_reset(int mode, const char *map);
    static void bg_win(int team);
    static void bg_points_sync(bool force = false);
    static const char *bg_teamname(int team); // "Wolf"/"Raven", defined with the point system below
    static const int BG_TFF_KILL_POINTS = 14; // locked scoring (Ed, Nov 6)
    static const int BG_TFF_WIN_POINTS = 1000;
    static bool bg_match_starting = false; // changemap issued, awaiting load
    static bool bg_start_active = false; // 10s start countdown running
    static int bg_start_until = 0;       // totalmillis deadline

    struct clientinfo;

    struct gameevent
    {
        virtual ~gameevent() {}

        virtual bool flush(clientinfo *ci, int fmillis);
        virtual void process(clientinfo *ci) {}

        virtual bool keepable() const { return false; }
    };

    struct timedevent : gameevent
    {
        int millis;

        bool flush(clientinfo *ci, int fmillis);
    };

    struct hitinfo
    {
        int target;
        int lifesequence;
        int rays;
        float dist;
        int headshot;
        vec dir;
    };

    struct shotevent : timedevent
    {
        int id, gun, headshot, numrays;
        vec from, to;
        vector<hitinfo> hits;
        vector<ivec> rays;

        void process(clientinfo *ci);
    };

    struct explodeevent : timedevent
    {
        int id, gun, direct;
        vector<hitinfo> hits;

        bool keepable() const { return true; }

        void process(clientinfo *ci);
    };

    struct suicideevent : gameevent
    {
        int type;

        void process(clientinfo *ci);

        suicideevent(int type) : type(type) {}
    };

    struct pickupevent : gameevent
    {
        int ent;

        void process(clientinfo *ci);
    };

    template <int N>
    struct projectilestate
    {
        int projs[N];
        int numprojs, last;

        projectilestate() : numprojs(0), last(0) {}

        void reset() { numprojs = 0; last = 0; }

        void add(int val)
        {
            if(last>=N) last = 0;
            projs[last++] = val;
            numprojs = max(numprojs+1, N);
        }

        bool remove(int val)
        {
            loopi(numprojs) if(projs[i]==val)
            {
                projs[i] = projs[--numprojs];
                return true;
            }
            return false;
        }

        bool check(int val)
        {
            loopi(numprojs) if(projs[i]==val) return true;
            return false;
        }
    };

    struct gamestate : fpsstate
    {
        vec o;
        int state, editstate;
        int lastdeath, deadflush, lastspawn, lifesequence;
        int lastshot;
        projectilestate<32> rockets, grenades;//, flames;
        int frags, flags, deaths, teamkills, shotdamage, damage;
        int assists, objectives; // BG scoreboard (protocol 288)
        int recentdamager[16]; int recentdamagems[16]; // assist window: enemy damagers this life
        int lasttimeplayed, timeplayed;
        float effectiveness;
        int lastburnpain, burnmillis;
        bool onfire, teamkilled, teamshooter;
        struct clientinfo *fireattacker;

        gamestate() : state(CS_DEAD), editstate(CS_DEAD), lifesequence(0), burnmillis(0), onfire(false), fireattacker(NULL) {}

        bool isalive(int gamemillis)
        {
            return state==CS_ALIVE || (state==CS_DEAD && gamemillis - lastdeath <= DEATHMILLIS);
        }

        bool waitexpired(int gamemillis)
        {
            return gamemillis - lastshot >= gunwait;
        }

        void reset()
        {
            if(state!=CS_SPECTATOR) state = editstate = CS_DEAD;
            maxhealth = 100;
            guts = 0;
            rockets.reset();
            grenades.reset();

            timeplayed = 0;
            effectiveness = 0;
            frags = flags = deaths = teamkills = shotdamage = damage = 0;
            assists = objectives = 0;
            loopi(16) { recentdamager[i] = -1; recentdamagems[i] = 0; }

            lastdeath = 0;

            teamkilled = teamshooter = false;
            burnmillis = 0;

            infectedType = 0;

            respawn();
        }

        void respawn()
        {
            fpsstate::respawn();
            o = vec(-1e10f, -1e10f, -1e10f);
            deadflush = 0;
            lastspawn = -1;
            lastshot = 0;
            onfire = false;
            fireattacker = NULL; // MMO hardening (Nov 27): never carry a stale attacker across a respawn
            loopi(16) { recentdamager[i] = -1; recentdamagems[i] = 0; }
        }

        void reassign()
        {
            respawn();
            rockets.reset();
            grenades.reset();
        }
    };

    struct savedscore
    {
        uint ip;
        string name;
        int maxhealth, frags, flags, deaths, teamkills, shotdamage, damage;
        int assists, objectives;
        int timeplayed;
        float effectiveness;
        int infectedType;

        void save(gamestate &gs)
        {
            maxhealth = gs.maxhealth;
            frags = gs.frags;
            flags = gs.flags;
            deaths = gs.deaths;
            teamkills = gs.teamkills;
            shotdamage = gs.shotdamage;
            damage = gs.damage;
            assists = gs.assists;
            objectives = gs.objectives;
            timeplayed = gs.timeplayed;
            effectiveness = gs.effectiveness;
            infectedType = gs.infectedType;
        }

        void restore(gamestate &gs)
        {
            if(gs.health==gs.maxhealth) gs.health = maxhealth;
            gs.maxhealth = maxhealth;
            gs.frags = frags;
            gs.flags = flags;
            gs.deaths = deaths;
            gs.teamkills = teamkills;
            gs.shotdamage = shotdamage;
            gs.damage = damage;
            gs.assists = assists;
            gs.objectives = objectives;
            gs.timeplayed = timeplayed;
            gs.effectiveness = effectiveness;
            gs.infectedType = infectedType;
        }
    };

    extern int gamemillis, nextexceeded;
    extern string smapname; // defined below; clientinfo::mapchange arms the BG map-sync spawn hold from it

    struct clientinfo
    {
        int clientnum, ownernum, connectmillis, sessionid, overflow;
        string clientid; // persistent per-install client id from N_RPG_HELLO / N_RPG_LOGIN ("" until it arrives; bots never send one). Pre-account characters are owned by this id and transfer into the account on login.
        string account; // account login (protocol 280): lower-case username, "" = not logged in. Character owner is "acct:<account>".
        int loginattempts, loginwindow; // account login rate limit: attempts in the current window (totalmillis start)
        int chatcount, chatwindow, chatmuteduntil; // Chat Phase B server flood mute (totalmillis window/deadline)
        int botgeneration; // MMO ambient fix (Nov 28): bot-slot generation, stamped fresh by aiman::getFreeSlot on every addai; ambient records match on (clientnum, generation) so a recycled slot never binds to a stale record
        string name, team, mapvote;
        string clanname; // nameplate clan line cache (Dec 13): last clan name broadcast via N_RPG_NAMEPLATE, "" = none
        int modevote;
        int privilege;
        int connectionState;
        bool local, timesync;
        int gameoffset, lastevent, pushed, exceeded;
        gamestate state;
        vector<gameevent *> events;
        vector<uchar> position, messages;
        uchar *wsdata;
        int wslen;
        vector<clientinfo *> bots;
        ustring authrandom;
        int ping, aireinit;
        // survival shop / death-rule state (dmsp): dmgmult is a percent (100 = base),
        // dmglevel counts damage upgrades, extralives are banked extra lives,
        // pendingquad arms quad at next round start,
        // deadout marks a human as out for the current round (death rule)
        int dmgmult, dmglevel, extralives, pendingquad;
        bool deadout;
        string clientmap;
        int mapcrc; 
        bool warned, gameclip;
        ENetPacket *getdemo, *getmap, *clipboard;
        // BG map auto-sync (protocol 289): bgsyncmap/attempts track
        // pushes for the current battleground map (max 3, >=10s
        // apart, retry timer in serverupdate); bgsyncholduntil is
        // the spawn-hold deadline (0 = no hold) armed on mapchange
        // to a battleground map and extended while a push is
        // outstanding, always with a timeout fallback so a client
        // is never held forever. Attempts deliberately survive a
        // same-map match restart (mapchange) so a broken client
        // cannot loop pushes by restarting.
        string bgsyncmap;
        int bgsyncattempts, bgsynclastpush, bgsyncretryat;
        int bgsyncholduntil, bgsyncholdmsg;
        bool bgsyncgaveup; // attempts exhausted for bgsyncmap: no more holds/pushes until manual /getmap or a different map
        ENetPacket *bgsyncpacket;
        int lastclipboard, needclipboard;
        stream *clientCertificate;
        int maploaded;
        // Environmental damage state (Dec 26, server-authoritative):
        // breathms counts down while the head is underwater and
        // refills 3x at the surface; envlasttick/envdrownacc drive
        // the 100ms env tick and the 1s drowning ticks; envbreathsent
        // /envsubsent throttle N_RPG_BREATH syncs. Fall tracking:
        // envfalling while physstate reports PHYS_FALL, envfallpeak
        // the highest feet z since leaving the ground, envlastpos/
        // envlastposms the previous N_POS sample (teleport/reset
        // detection). All reset on mapchange/death (env tick).
        int breathms, envlasttick, envdrownacc, envbreathsent;
        bool envsubsent, envfalling, envhavepos;
        float envfallpeak;
        vec envlastpos;
        int envlastposms;
        vector<AppliedWeaponEffect> effects;
        clientinfo() : getdemo(NULL), getmap(NULL), clipboard(NULL), bgsyncpacket(NULL), clientCertificate(NULL) { reset(); }
        ~clientinfo() { events.deletecontents(); cleanclipboard(); DELETEP(clientCertificate); }

        void addevent(gameevent *e)
        {
            if(state.state==CS_SPECTATOR || events.length()>100) delete e;
            else events.add(e);
        }

        enum
        {
            PUSHMILLIS = 2500
        };

        int calcpushrange()
        {
            ENetPeer *peer = getclientpeer(ownernum);
            return PUSHMILLIS + (peer ? peer->roundTripTime + peer->roundTripTimeVariance : ENET_PEER_DEFAULT_ROUND_TRIP_TIME);
        }

        bool checkpushed(int millis, int range)
        {
            return millis >= pushed - range && millis <= pushed + range;
        }

        void scheduleexceeded()
        {
            if(state.state!=CS_ALIVE || !exceeded) return;
            int range = calcpushrange();
            if(!nextexceeded || exceeded + range < nextexceeded) nextexceeded = exceeded + range;
        }

        void setexceeded()
        {
            if(state.state==CS_ALIVE && !exceeded && !checkpushed(gamemillis, calcpushrange())) exceeded = gamemillis;
            scheduleexceeded();
        }

        void setpushed()
        {
            pushed = max(pushed, gamemillis);
            if(exceeded && checkpushed(exceeded, calcpushrange())) exceeded = 0;
        }

        bool checkexceeded()
        {
            return state.state==CS_ALIVE && exceeded && gamemillis > exceeded + calcpushrange();
        }

        void mapchange()
        {
            mapvote[0] = 0;
            modevote = INT_MAX;
            state.reset();
            events.deletecontents();
            overflow = 0;
            timesync = false;
            lastevent = 0;
            exceeded = 0;
            pushed = 0;
            dmgmult = 100;
            dmglevel = 0;
            extralives = 0;
            pendingquad = 0;
            deadout = false;
            clientmap[0] = '\0';
            mapcrc = 0;
            warned = false;
            gameclip = false;
            maploaded = 0;
            breathms = rpg::env::BREATH_MAX_MS;
            envlasttick = 0;
            envdrownacc = 0;
            envbreathsent = -1; // force a breath sync on the next env tick
            envsubsent = false;
            envfalling = false;
            envhavepos = false;
            envfallpeak = 0;
            envlastpos = vec(0, 0, 0);
            envlastposms = 0;
            // BG map auto-sync: hold spawning on a battleground map
            // until the client's bundle hash matches (or the 60s
            // pre-hash deadline passes - never held forever; 60s
            // because a battleground map load itself can take most
            // of a minute, Scout Dec 29). A different battleground
            // map resets the push attempts.
            if(rpg::bgmap(smapname))
            {
                if(strcmp(bgsyncmap, smapname)) { bgsyncattempts = 0; bgsyncretryat = 0; bgsyncgaveup = false; }
                bgsyncholduntil = bgsyncgaveup ? 0 : totalmillis + 60000;
                bgsyncholdmsg = 0;
            }
            else { bgsyncholduntil = 0; bgsyncretryat = 0; }
        }

        void reassign()
        {
            state.reassign();
            events.deletecontents();
            timesync = false;
            lastevent = 0;
        }

        void cleanclipboard(bool fullclean = true)
        {
            if(clipboard) { if(--clipboard->referenceCount <= 0) enet_packet_destroy(clipboard); clipboard = NULL; }
            if(fullclean) lastclipboard = 0;
        }

        void reset()
        {
            name[0] = team[0] = clanname[0] = 0;
            privilege = PRIV_NONE;
            connectionState = CONNECTION_STATE_NONE;
            clientid[0] = '\0'; // no client id until N_RPG_HELLO / N_RPG_LOGIN arrives
            account[0] = '\0'; // account login (protocol 280): not logged in
            loginattempts = 0; loginwindow = 0;
            chatcount = 0; chatwindow = 0; chatmuteduntil = 0;
            local = false;
            position.setsize(0);
            messages.setsize(0);
            ping = 0;
            aireinit = 0;
            botgeneration = 0;
            needclipboard = 0;
            bgsyncmap[0] = '\0';
            bgsyncattempts = bgsynclastpush = bgsyncretryat = 0;
            bgsyncholduntil = bgsyncholdmsg = 0;
            bgsyncgaveup = false;
            DELETEP(clientCertificate);
            cleanclipboard();
            mapchange();
        }

        int geteventmillis(int servmillis, int clientmillis)
        {
            if(!timesync || (events.empty() && state.waitexpired(servmillis)))
            {
                timesync = true;
                gameoffset = servmillis - clientmillis;
                return servmillis;
            }
            else return gameoffset + clientmillis;
        }
    };


    struct ban
    {
        int time, expire;
        uint ip;
    };

    namespace aiman
    {
        extern void removeai(clientinfo *ci);
        extern void clearai();
        extern void resetai();
        extern void scheduleresetai();
        extern void doresetai();
        extern void checkai();
        extern void reqadd(clientinfo *ci, ai::AiType type, int skill);
        extern void reqdel(clientinfo *ci, ai::AiType type);
        extern void setbotlimit(clientinfo *ci, int limit);
        extern void setbotbalance(clientinfo *ci, bool balance);
        extern void changemap();
        extern void addclient(clientinfo *ci);
        extern void changeteam(clientinfo *ci);

        extern clientinfo *addai(int skill, int limit, ai::AiType aiType = ai::AI_TYPE_BOT);
        extern void deleteai(clientinfo *ci);
        extern void reinitai(clientinfo *ci); // RPG ability-layer test spawner runs the normal spawn pipeline eagerly
        extern const char *chooseteam(); // BG bot team assignment: smallest team (aiman.h)
        extern void balanceteams(); // BG bot team assignment: even the sides (aiman.h)
    }

    #define MM_MODE 0xF
    #define MM_AUTOAPPROVE 0x1000
    #define MM_PRIVSERV (MM_MODE | MM_AUTOAPPROVE)
    #define MM_PUBSERV ((1<<MM_OPEN) | (1<<MM_VETO))
    #define MM_COOPSERV (MM_AUTOAPPROVE | MM_PUBSERV | (1<<MM_LOCKED))

    bool notgotitems = true;        // true when map has changed and waiting for clients to send item
    // Fresh server starts in RPG mode (Dec 11, Ed): rotatemap on first
    // connect loads DEFAULT_MAP with this mode; 0 meant FFA on rpg_01.
    // BG instances override via startmap/startmode in serverinit.
    int gamemode = DEFAULT_MODE;
    int gamemillis = 0, gamelimit = 0, nextexceeded = 0, gamespeed = 100;
    bool gamepaused = false, shouldstep = true, waitingForMapLoad = false;

    string smapname = "";
    // Battleground instances (Dec 7, 2026): startup map/mode from server.lua.
    // A dedicated BG instance sets map/mode in its server.lua (e.g. map =
    // "ctf_twinkeeps_b1", mode = 7); serverinit() loads it before the first
    // client connects. Empty startmap = default behaviour (first connect
    // rotates to DEFAULT_MAP), so the RPG world server is untouched.
    // On the server build these get FFI get_/set_ accessors for free
    // (shared/command_server.h); on the client build they are plain vars.
    SVAR(startmap, "");
    VAR(startmode, MIN_GAMEMODE, 0, MAX_GAMEMODE);
    // --- Battleground instances (Step D, Dec 8): queue -> redirect ---
    // The world server's queue no longer changemaps into a BG. The
    // bg_redirect_* vars are the original queue-end assignment channel;
    // load balancing (Dec 13, below) supersedes it with reservation at
    // queue formation, but the vars stay so an older Lua module still
    // answers instead of hanging a queue. The instance arms its match
    // start when its Lua module sees the master list it as queueing,
    // and starts the match once the redirected players arrive (grace
    // window, then the normal changemap load-completion path). All of
    // these are VARs so the Lua side gets FFI get_/set_ accessors.
    static bool bg_isinstance() { return startmap[0] != 0; } // only instances start on a BG map
    VAR(bg_redirect_state, 0, 0, 18);   // 0 idle, else queued mode awaiting assignment (world)
    VAR(bg_redirect_count, 0, 0, 128);  // queued members at queue end (world)
    VAR(bg_redirect_go, 0, 0, 1);       // Lua sets 1 when the instance address is ready
    SVAR(bg_redirect_ip, "");           // instance ip (Lua)
    VAR(bg_redirect_port, 0, 0, 65535);  // instance port (Lua)
    VAR(bg_redirect_id, 0, 0, 1000000);  // instance id (Lua)
    VAR(bg_redirect_failed, 0, 0, 1);    // Lua sets 1 when no instance is available
    VAR(bg_redirect_armed, 0, 0, 1);     // Lua sets 1 on assignment (instance); C++ clears on start/expire
    SVAR(bg_world_ip, "");              // world return address (Lua, from master)
    VAR(bg_world_port, 0, 0, 65535);     // world return port (Lua)
    // Load balancing (Dec 13, 2026): reservation channel (world). C++
    // raises bg_reserve_state = mode when a queue forms (and retries
    // while no instance is idle); the Lua module picks ANY idle pool
    // instance (preferring one already on that bg_type, else retyping
    // another idle instance in the master: status=queueing plus
    // bg_type/map/mode in one POST), then answers go+ip/port/id or
    // failed. bg_release_id hands a reserved instance back (queue
    // dissolved); Lua POSTs status=idle and clears it. On the instance,
    // bg_assign_mode/bg_assign_map carry the assigned mode/map from the
    // master entry (Lua sets them when arming); C++ preloads that
    // map/mode while the queue countdown runs and starts the match on
    // it, so a pool instance is never stuck on its startup type.
    VAR(bg_reserve_state, 0, 0, 18);     // 0 idle, else mode awaiting a reservation (world)
    VAR(bg_reserve_go, 0, 0, 1);         // Lua sets 1 when the reserved address is ready
    SVAR(bg_reserve_ip, "");             // reserved instance ip (Lua)
    VAR(bg_reserve_port, 0, 0, 65535);   // reserved instance port (Lua)
    VAR(bg_reserve_id, 0, 0, 1000000);   // reserved instance id (Lua)
    VAR(bg_reserve_failed, 0, 0, 1);     // Lua sets 1 when no instance is idle
    VAR(bg_release_id, 0, 0, 1000000);   // instance id to release; Lua clears after POST (world)
    VAR(bg_assign_mode, 0, 0, 18);       // assigned mode (instance, from master via Lua)
    SVAR(bg_assign_map, "");             // assigned map (instance, from master via Lua)
    static bool bg_assign_loaded = false; // assigned map/mode already preloaded this arm
    static vector<int> bg_redirect_members;        // clientnums at queue end (world)
    static vector<std::string> bg_redirect_names;  // character names at queue end (world)
    static int bg_redirect_until = 0;      // totalmillis deadline for the Lua answer
    static int bg_redirect_arm_time = 0;   // totalmillis when the instance was armed
    static int bg_redirect_first_seen = 0; // totalmillis first human connected after arming
    // Lua-visible match state (the Lua bginstances module polls this to
    // flip the master status idle -> in_progress -> idle). match_starting
    // is true from the instance's match-start changemap until load
    // completion, when it clears and match_active sets in the same
    // breath, so there is no gap: the module can tell "starting" apart
    // from "assignment expired". Server build only: on the client build
    // VAR is a plain console var and EXPORT does not exist, and the
    // listen-server path never runs the Lua module.
#ifndef CLIENT
    EXPORT(int get_bg_match_active()) { return bg_match_active ? 1 : 0; }
    EXPORT(int get_bg_match_starting()) { return bg_match_starting ? 1 : 0; }
#endif
    // The redirect helpers live below, after the `clients` declaration
    // (they loop over clients); all callers are below that point too.
    int interm = 0;
    enet_uint32 lastsend = 0;
    int mastermode = MM_OPEN, mastermask = MM_PRIVSERV;
    stream *mapdata = NULL;

    vector<uint> allowedips;
    vector<ban> bannedips;
    void addban(uint ip, int expire)
    {
        allowedips.removeobj(ip);
        ban b;
        b.time = totalmillis;
        b.expire = totalmillis + expire;
        b.ip = ip;
        loopv(bannedips) if(bannedips[i].expire - b.expire > 0) { bannedips.insert(i, b); return; }
        bannedips.add(b);
    }
    vector<clientinfo *> connects, clients, bots;
    // Send every connected human back to the world server. Falls back to
    // N_BG_LEFT (disconnect to the menu) when the world address was never
    // learned from the master.
    static void bg_redirect_to_world()
    {
        loopv(clients)
        {
            clientinfo *ci = clients[i];
            if(!ci || ci->connectionState != CONNECTION_STATE_CONNECTED || ci->state.ai.type != ai::AI_TYPE_NONE) continue;
            if(bg_world_ip[0] && bg_world_port > 0)
            {
                sendf(ci->clientnum, 1, "risii", N_BG_REDIRECT, bg_world_ip, bg_world_port, 0);
                conoutf("bg: returning '%s' to the world (%s:%d)", ci->name, (const char *)bg_world_ip, bg_world_port);
            }
            else
            {
                sendf(ci->clientnum, 1, "ri", N_BG_LEFT);
                conoutf("bg: world address unknown, disconnecting '%s' to the menu", ci->name);
            }
        }
    }
    // Reset match state on an instance without a changemap (the changemap
    // path clears these itself; the redirect path must do it explicitly so
    // the next assignment starts clean). Pending Embers were already banked
    // by checkintermission before the scoreboard, so the clear is a no-op
    // there; it covers the last-human-leave path, where they are forfeited.
    static void bg_reset_match()
    {
        bg_match_active = false;
        bg_points_reset(0, smapname);
        bg_deletebots();
        bg_pending.clear();
        bg_match_embers.clear();
        bg_winner = 0;
        bg_pending_winner = 0;
        bg_hold_ms[0] = bg_hold_ms[1] = 0;
        bg_score[0] = bg_score[1] = 0;
    }
    void kickclients(uint ip, clientinfo *actor = NULL, int priv = PRIV_NONE)
    {
        loopvrev(clients)
        {
            clientinfo &c = *clients[i];
            if(c.state.ai.type != ai::AI_TYPE_NONE || c.privilege >= PRIV_ADMIN || c.local) continue;
            if(actor && ((c.privilege > priv && !actor->local) || c.clientnum == actor->clientnum)) continue;
            if(getclientip(c.clientnum) == ip) disconnect_client(c.clientnum, DISC_KICK);
        }
    }
 
    struct maprotation
    {
        static int exclude;
        int modes;
        string map;
        
        int calcmodemask() const { return modes&(1<<RR_NUM_GAMEMODE) ? modes & ~exclude : modes; }
        bool hasmode(int mode) const { return (calcmodemask() & (1 << (getGameMode(mode)->id-MIN_GAMEMODE))) != 0; }

        int findmode(int mode) const
        {
            if(!hasmode(mode)) RR_FOREACH_GAMEMODE if(hasmode(gameModes[i].id)) return i;
            return mode;
        }

        bool match(int reqmode, const char *reqmap) const
        {
            return hasmode(reqmode) && (!map[0] || !reqmap[0] || !strcmp(map, reqmap));
        }

        bool includes(const maprotation &rot) const
        {
            return rot.modes == modes ? rot.map[0] && !map[0] : (rot.modes & modes) == rot.modes;
        }
    };
    int maprotation::exclude = 0;
    vector<maprotation> maprotations;
    int curmaprotation = 0;

    VAR(lockmaprotation, 0, 0, 2);

    void maprotationreset()
    {
        maprotations.setsize(0);
        curmaprotation = 0;
        maprotation::exclude = 0;
    }

    void nextmaprotation()
    {
        curmaprotation++;
        if(maprotations.inrange(curmaprotation) && maprotations[curmaprotation].modes) return;
        do curmaprotation--;
        while(maprotations.inrange(curmaprotation) && maprotations[curmaprotation].modes);
        curmaprotation++;
    }

    int findmaprotation(int mode, const char *map)
    {
        for(int i = max(curmaprotation, 0); i < maprotations.length(); i++)
        {
            maprotation &rot = maprotations[i];
            if(!rot.modes) break;
            if(rot.match(mode, map)) return i;
        }
        int start;
        for(start = max(curmaprotation, 0) - 1; start >= 0; start--) if(!maprotations[start].modes) break;
        start++;
        for(int i = start; i < curmaprotation; i++)
        {
            maprotation &rot = maprotations[i];
            if(!rot.modes) break;
            if(rot.match(mode, map)) return i;
        }
        int best = -1;
        loopv(maprotations)
        {
            maprotation &rot = maprotations[i];
            if(rot.match(mode, map) && (best < 0 || maprotations[best].includes(rot))) best = i;
        }
        return best;
    }

    bool searchmodename(const char *haystack, const char *needle)
    {
        if(!needle[0]) return true;
        do
        {
            if(needle[0] != '.')
            {
                haystack = strchr(haystack, needle[0]);
                if(!haystack) break;
                haystack++;
            }
            const char *h = haystack, *n = needle+1;
            for(; *h && *n; h++)
            {
                if(*h == *n) n++;
                else if(*h != ' ') break; 
            }
            if(!*n) return true;
            if(*n == '.') return !*h;
        } while(needle[0] != '.');
        return false;
    }

    int genmodemask(vector<char *> &modes)
    {
        int modemask = 0;
        loopv(modes)
        {
            const char *mode = modes[i];
            int op = mode[0];
            switch(mode[0])
            {
                case '*':
                    modemask |= 1<<RR_NUM_GAMEMODE;
                    RR_FOREACH_GAMEMODEk if(m_checknot(gameModes[k].id, M_DEMO|M_EDIT|M_LOCAL)) modemask |= 1<<k;
                    continue;
                case '!':
                    mode++;
                    if(mode[0] != '?') break;
                case '?':
                    mode++;
                    RR_FOREACH_GAMEMODEk if(searchmodename(gameModes[k].name, mode))
                    {
                        if(op == '!') modemask &= ~(1<<k);
                        else modemask |= 1<<k;
                    }
                    continue;
            }
            int modenum = INT_MAX;
            if(isdigit(mode[0])) modenum = atoi(mode);
            else RR_FOREACH_GAMEMODEk if(searchmodename(gameModes[k].name, mode)) { modenum = k; break; }
            if(!m_valid(modenum)) continue;
            switch(op)
            {
                case '!': modemask &= ~(1 << (modenum)); break;
                default: modemask |= 1 << (modenum); break;
            }
        }
        return modemask;
    }
         
    bool addmaprotation(int modemask, const char *map)
    {
        if(!map[0]) RR_FOREACH_GAMEMODEk if(modemask&(1<<k) && !m_check(k, M_EDIT)) modemask &= ~(1<<k);
        if(!modemask) return false;
        if(!(modemask&(1<<RR_NUM_GAMEMODE))) maprotation::exclude |= modemask;
        maprotation &rot = maprotations.add();
        rot.modes = modemask;
        copystring(rot.map, map);
        return true;
    }
    #ifdef CLIENT
    void addmaprotations(tagval *args, int numargs)
    {
        vector<char *> modes, maps;
        for(int i = 0; i + 1 < numargs; i += 2)
        {
            explodelist(args[i].getstr(), modes);
            explodelist(args[i+1].getstr(), maps);
            int modemask = genmodemask(modes);
            if(maps.length()) loopvj(maps) addmaprotation(modemask, maps[j]);
            else addmaprotation(modemask, "");
            modes.deletearrays();
            maps.deletearrays();
        }
        if(maprotations.length() && maprotations.last().modes)
        {
            maprotation &rot = maprotations.add();
            rot.modes = 0;
            rot.map[0] = '\0';
        }
    }
    
    COMMAND(maprotationreset, "");
    COMMANDN(maprotation, addmaprotations, "ss2V");
    #endif

    struct demofile
    {
        string info, name;
        uchar *data;
        int len;
    };

    #define MAXDEMOS 5
    vector<demofile> demos;

    bool demonextmatch = false;
    stream *demotmp = NULL, *demorecord = NULL, *demoplayback = NULL;
    int nextplayback = 0, demomillis = 0;

    VARFP(localrecorddemo, 0, 0, 2, demonextmatch = localrecorddemo != 0 ); // default 0: demo recording is OFF (Ed, Nov 9)
    VAR(restrictdemos, 0, 1, 1);

    VAR(restrictpausegame, 0, 0, 1);
    VAR(restrictgamespeed, 0, 0, 1);

    //add server vars here
    SVAR(serverdesc, "");
    SVAR(serverpass, "");
    SVAR(adminpass, "");

    VAR(maxzombies, 0, 20, 100);
    VAR(flaglimit, 0, 10, 100);
    VAR(timelimit, 0, 10, 1000);
    VAR(allowweaps, 0, 0, 2);
    VAR(persistteams, 0, 0, 1);
    VAR(intermissionstats, 0, 1, 1);

    struct teamkillkick
    {
        int modes, limit, ban;

        bool match(int mode) const
        {
            return (modes&(1<<(mode)))!=0;
        }

        bool includes(const teamkillkick &tk) const
        {
            return tk.modes != modes && (tk.modes & modes) == tk.modes;
        }
    };
    vector<teamkillkick> teamkillkicks;

    void teamkillkickreset()
    {
        teamkillkicks.setsize(0);
    }

    #ifdef CLIENT
    void addteamkillkick(char *modestr, int *limit, int *ban)
    {
        vector<char *> modes;
        explodelist(modestr, modes);
        teamkillkick &kick = teamkillkicks.add();
        kick.modes = genmodemask(modes);
        kick.limit = *limit;
        kick.ban = *ban > 0 ? *ban*60000 : (*ban < 0 ? 0 : 30*60000); 
        modes.deletearrays();
    }

    COMMAND(teamkillkickreset, "");
    COMMANDN(teamkillkick, addteamkillkick, "sii");
    #endif

    struct teamkillinfo
    {
        uint ip;
        int teamkills;
    };
    vector<teamkillinfo> teamkills;
    bool shouldcheckteamkills = false;

    void addteamkill(clientinfo *actor, clientinfo *victim, int n)
    {
        if(!m_timed || actor->state.ai.type != ai::AI_TYPE_NONE || actor->local || actor->privilege || (victim && victim->state.ai.type != ai::AI_TYPE_NONE)) return;
        shouldcheckteamkills = true;
        uint ip = getclientip(actor->clientnum);
        loopv(teamkills) if(teamkills[i].ip == ip) 
        { 
            teamkills[i].teamkills += n;
            return;
        }
        teamkillinfo &tk = teamkills.add();
        tk.ip = ip;
        tk.teamkills = n;
    }

    void checkteamkills()
    {
        teamkillkick *kick = NULL;
        if(m_timed) loopv(teamkillkicks) if(teamkillkicks[i].match(gamemode) && (!kick || kick->includes(teamkillkicks[i])))
            kick = &teamkillkicks[i];
        if(kick) loopvrev(teamkills)
        {
            teamkillinfo &tk = teamkills[i];
            if(tk.teamkills >= kick->limit)
            {
                if(kick->ban > 0) addban(tk.ip, kick->ban);
                kickclients(tk.ip);
                teamkills.removeunordered(i);
            }
        }
        shouldcheckteamkills = false;
    }

    void *newclientinfo() { return new clientinfo; }
    void deleteclientinfo(void *ci) { delete (clientinfo *)ci; }

    clientinfo *getinfo(int n)
    {
        if(n < MAXCLIENTS) return (clientinfo *)getclientinfo(n);
        n -= MAXCLIENTS;
        return bots.inrange(n) ? bots[n] : NULL;
    }

    uint mcrc = 0;
    vector<entity> ments;
    vector<server_entity> sents;
    vector<savedscore> scores;

    void pausegame(bool val, clientinfo *ci = NULL);

    int msgsizelookup(int msg)
    {
        static int sizetable[NUMSV] = { -1 };
        if(sizetable[0] < 0)
        {
            memset(sizetable, -1, sizeof(sizetable));
            for(const int *p = msgsizes; *p >= 0; p += 2) sizetable[p[0]] = p[1];
        }
        return msg >= 0 && msg < NUMSV ? sizetable[msg] : -1;
    }

    const char *modename(int n, const char *unknown)
    {
        const GameMode *mode = getGameMode(n);

        if(mode)
        {
            return mode->name;
        }
        return unknown;
    }

    const char *mastermodename(int n, const char *unknown)
    {
        return (n>=MM_START && size_t(n-MM_START)<sizeof(mastermodenames)/sizeof(mastermodenames[0])) ? mastermodenames[n-MM_START] : unknown;
    }

    const char *privname(int type)
    {
        return getPrivilegeName(type);
    }

    void sendservmsg(const char *s)
    {
#ifndef STANDALONE
        if(!clients.length())
#endif
            conoutf("Broadcast: %s", s);
        sendf(-1, 1, "ris", N_SERVMSG, s);
    }

    void sendservmsgf(int cn, const char *f, ...)
    {
        defvformatstring(str, f, f);
        sendservmsg(str);
    }

    void sendservmsgf(const char *fmt, ...)
    {
         defvformatstring(s, fmt, fmt);
        sendservmsg(s);
    }

    // MMO phase 2 (Nov 27): distance-scoped broadcast. Same format
    // language as sendf, but only connected humans within radius of o
    // receive it. Spectators are included (their state.o is where they
    // are watching from); bots never receive (they have no peer to hear
    // it). exclude works like sendf's 'x' code: that clientnum is
    // skipped even when in range (the shooter of a SHOTFX renders it
    // locally). Use for positional/cosmetic events only — anything the
    // client needs as world state (teams, map, scores, appearance,
    // disconnects, chat) stays a full broadcast.
    static const float RPG_NEAR_RADIUS = 100.0f; // loot, bolts, effects, fire, teleports, buys
    static const float RPG_FAR_RADIUS = 200.0f;  // deaths, damage numbers, AoE visuals (must cover 120u cast range + AoE radius, Dec 23)
    static void sendfnear(const vec &o, float radius, int chan, int exclude, const char *format, ...)
    {
        loopv(clients)
        {
            clientinfo *cq = clients[i];
            if(cq->state.ai.type != ai::AI_TYPE_NONE || cq->connectionState != CONNECTION_STATE_CONNECTED) continue;
            if(cq->clientnum == exclude) continue;
            if(cq->state.o.dist(o) > radius) continue;
            va_list args;
            va_start(args, format);
            vsendf(cq->clientnum, chan, format, args);
            va_end(args);
        }
    }

// --- RPG: Shattered Shield persistence (milestone steps 1+2, additive; see src/rpg) ---
    #ifdef CLIENT
    void rpgstats_cmd(tagval *args, int numargs)
    {
        if(numargs < 1 || !args[0].getstr()[0]) { conoutf("usage: rpgstats <name>"); return; }
        if(!rpg::connected()) { conoutf("rpgstats: character database is not open"); return; }
        int level = 0, xp = 0;
        if(!rpg::getstats(args[0].getstr(), level, xp)) conoutf("rpgstats: no character named '%s'", args[0].getstr());
        else conoutf("rpgstats: %s -- level %d, xp %d", args[0].getstr(), level, xp);
    }
    COMMANDN(rpgstats, rpgstats_cmd, "sV");
    #endif

    static void rpg_syncinv(clientinfo *cq); // defined with the inventory ops below
    static void rpg_qmsg(clientinfo *cq, const char *line); // quest engine v2, defined below
    static void rpg_toast(clientinfo *cq, bool ok, const char *msg); // social action toasts, defined below
    struct rpg_party;
    static rpg_party *rpg_findparty(const char *name);
    static clientinfo *rpg_findclient(const char *name);
    #define RPG_PARTY_MAX 5
    struct rpg_party
    {
        int id;
        string leader;                  // character name
        string members[RPG_PARTY_MAX];  // includes leader
        int nmembers;
        string invites[RPG_PARTY_MAX];  // pending invitee names
        int inviteexpires[RPG_PARTY_MAX]; // totalmillis expiry per invite slot
        int ninvites;
    };
    static vector<rpg_party> rpg_parties;
    static int rpg_nextpartyid = 1;
    // fixed-array slot helpers (string is char[260]; no vector<string>)
    static int rpg_pslot_find(string *arr, int n, const char *name)
    {
        loopi(n) if(!strcmp(arr[i], name)) return i;
        return -1;
    }
    static bool rpg_pslot_add(string *arr, int &n, const char *name)
    {
        if(n >= RPG_PARTY_MAX || rpg_pslot_find(arr, n, name) >= 0) return false;
        copystring(arr[n++], name);
        return true;
    }
    static bool rpg_pslot_del(string *arr, int &n, const char *name)
    {
        int idx = rpg_pslot_find(arr, n, name);
        if(idx < 0) return false;
        for(int k = idx; k < n - 1; k++) copystring(arr[k], arr[k+1]);
        n--;
        return true;
    }
    // Remove one party invite, keeping the expiry array in step.
    static bool rpg_party_invitedel(rpg_party *p, const char *name)
    {
        int idx = rpg_pslot_find(p->invites, p->ninvites, name);
        if(idx < 0) return false;
        for(int k = idx; k < p->ninvites - 1; k++)
        {
            copystring(p->invites[k], p->invites[k+1]);
            p->inviteexpires[k] = p->inviteexpires[k+1];
        }
        p->ninvites--;
        return true;
    }
    // --- clan system v1: in-memory invites (membership persists in rpg.db) ---
    // Dec 29 (Ed): group and clan invites expire after 2 minutes so
    // a prompt window never hangs forever; expiry toasts both sides
    // and syncs the window clear (rpg_invite_tick).
    #define RPG_INVITE_TTL_MS 120000
    struct rpg_claninvite { int clan_id; string target; string inviter; int expires; };
    static vector<rpg_claninvite> rpg_claninvites;
    static void rpg_syncclan(clientinfo *cq)
    {
        if(!cq) return;
        int id = rpg::clan_of(cq->name);
        int rank = id > 0 ? rpg::clan_rank(cq->name) : -1;
        string cname, ctag;
        cname[0] = ctag[0] = '\0';
        if(id > 0) rpg::clan_info(id, cname, ctag, NULL);
        sendf(cq->clientnum, 1, "ri3ss", N_RPG_CLAN, id, rank, cname, ctag);
        // Nameplates (Dec 13, Ed): everyone else needs this client's
        // clan name for the second line over their head. Broadcast
        // only on change (rpg_syncclan also rides every inventory
        // sync); clientinfo.clanname is the cache.
        if(strcmp(cq->clanname, cname))
        {
            copystring(cq->clanname, cname);
            sendf(-1, 1, "riis", N_RPG_NAMEPLATE, cq->clientnum, cname);
        }
    }
    static void rpg_clan_broadcast(int clan_id, const char *line, clientinfo *except = NULL)
    {
        if(clan_id <= 0 || !line) return;
        char names[32][64]; int ranks[32];
        int n = rpg::clan_memberlist(clan_id, names, ranks, 32);
        loopi(n)
        {
            clientinfo *m = rpg_findclient(names[i]);
            if(m && m != except) rpg_qmsg(m, line);
        }
    }
    static void rpg_clan_roster(clientinfo *cq)
    {
        int id = rpg::clan_of(cq->name);
        if(id <= 0) { rpg_qmsg(cq, "You are not in a clan. (/clancreate <name> <tag>)"); return; }
        string cname, ctag, cleader;
        rpg::clan_info(id, cname, ctag, cleader);
        defformatstring(head)("Clan %s [%s] (leader: %s):", cname, ctag, cleader);
        rpg_qmsg(cq, head);
        char names[32][64]; int ranks[32];
        int n = rpg::clan_memberlist(id, names, ranks, 32);
        loopi(n)
        {
            bool online = rpg_findclient(names[i]) != NULL;
            char rn[32]; // .148: rank names are stored per clan now
            if(!rpg::clan_rankname(id, ranks[i], rn, sizeof(rn))) copystring(rn, "Member", sizeof(rn));
            defformatstring(ml)("  %s — %s (%s)", names[i], rn, online ? "online" : "offline");
            rpg_qmsg(cq, ml);
        }
    }

    // --- social window v1 (.148, Nov 25): chunked SOCSYNC sends ---
    // Same clear + append protocol as N_RPG_RECIPES: an empty payload for
    // a kind clears the client's list, then <200-char chunks append lines
    // (the 260-char `string` buffer cannot hold a whole roster).
    static void rpg_social_send(clientinfo *cq, int kind, const char *payload)
    {
        if(!cq) return;
        sendf(cq->clientnum, 1, "riis", N_RPG_SOCSYNC, kind, "");
        if(!payload || !payload[0]) return;
        string out;
        out[0] = '\0';
        const char *cur = payload;
        while(cur && *cur)
        {
            const char *nl = strchr(cur, '\n');
            int linelen = nl ? (int)(nl - cur) : (int)strlen(cur);
            if(out[0] && (int)strlen(out) + 1 + linelen > 200)
            {
                sendf(cq->clientnum, 1, "riis", N_RPG_SOCSYNC, kind, out);
                out[0] = '\0';
            }
            if(out[0]) concatstring(out, "\n");
            int olen = (int)strlen(out);
            if(olen + linelen < (int)sizeof(out)) { memcpy(out + olen, cur, linelen); out[olen + linelen] = '\0'; }
            cur = nl ? nl + 1 : NULL;
        }
        if(out[0]) sendf(cq->clientnum, 1, "riis", N_RPG_SOCSYNC, kind, out);
    }
    // Case-insensitive substring search (no strcasestr on MinGW).
    static bool soc_contains_ci(const char *hay, const char *needle)
    {
        if(!needle || !needle[0]) return true;
        if(!hay) return false;
        int hn = (int)strlen(hay), nn = (int)strlen(needle);
        for(int i = 0; i + nn <= hn; i++)
        {
            int j = 0;
            while(j < nn && tolower((unsigned char)hay[i + j]) == tolower((unsigned char)needle[j])) j++;
            if(j == nn) return true;
        }
        return false;
    }
    // One roster member line: name, rank, rankname, online, zone, level,
    // class, lastseen, note, onote. Zone is the live map while online, the
    // last saved map while offline; class comes from the character row.
    static void rpg_social_memberline(char *dst, int dstlen, const char *name, int rank, const char *rankname, bool showonote)
    {
        if(!dst || dstlen <= 0) return;
        dst[0] = '\0';
        bool online = rpg_findclient(name) != NULL;
        int level = 1, lastseen = 0;
        char cmap[64];
        cmap[0] = '\0';
        rpg::charinfo(name, &level, NULL, 0, cmap, sizeof(cmap), &lastseen);
        char cls[32];
        if(!rpg::classforname(name, cls, sizeof(cls))) copystring(cls, "-", sizeof(cls));
        const char *zone = online ? smapname : cmap;
        char last[32];
        if(online) copystring(last, "Online", sizeof(last));
        else rpg::fmt_timeago(lastseen, last, sizeof(last));
        char note[32], onote[32];
        note[0] = onote[0] = '\0';
        rpg::clan_getnotes(name, note, sizeof(note), onote, sizeof(onote));
        formatstring(dst)("%s\x1f%d\x1f%s\x1f%d\x1f%s\x1f%d\x1f%s\x1f%s\x1f%s\x1f%s",
            name, rank, rankname ? rankname : "", online ? 1 : 0,
            zone && zone[0] ? zone : "-", level, cls[0] ? cls : "-", last,
            note, showonote ? onote : "");
    }
    static void rpg_social_sync(clientinfo *cq, int kind, const char *arg)
    {
        if(!cq) return;
        // 8192 chars: a full 32-member roster runs ~4.8KB assembled line
        // by line, then sent chunked (never a single wire string).
        char payload[8192];
        payload[0] = '\0';
        switch(kind)
        {
            case SOC_ROSTER:
            {
                int id = rpg::clan_of(cq->name);
                if(id <= 0) { rpg_social_send(cq, kind, ""); return; } // clear only
                int myrank = rpg::clan_rank(cq->name);
                string cname, ctag, cleader;
                rpg::clan_info(id, cname, ctag, cleader);
                char motd[129], info[121];
                rpg::clan_getmotd(id, motd, sizeof(motd));
                rpg::clan_getinfo(id, info, sizeof(info));
                int count = rpg::clan_membercount(id);
                char names[32][64]; int ranks[32];
                int n = rpg::clan_memberlist(id, names, ranks, 32);
                int online = 0;
                loopi(n) if(rpg_findclient(names[i])) online++;
                defformatstring(head)("%s\x1f%s\x1f%s\x1f%d\x1f%d\x1f%d",
                    cname, ctag, cleader, count, online, rpg::clan_rankprivs(id, myrank));
                copystring(payload, head, sizeof(payload));
                if(motd[0]) { concatstring(payload, "\nMOTD\x1f", sizeof(payload)); concatstring(payload, motd, sizeof(payload)); }
                if(info[0]) { concatstring(payload, "\nINFO\x1f", sizeof(payload)); concatstring(payload, info, sizeof(payload)); }
                bool showonote = rpg::clan_haspriv(cq->name, rpg::CLAN_PRIV_ONOTE);
                loopi(n)
                {
                    char rn[32];
                    if(!rpg::clan_rankname(id, ranks[i], rn, sizeof(rn))) copystring(rn, "Member", sizeof(rn));
                    char line[256];
                    rpg_social_memberline(line, sizeof(line), names[i], ranks[i], rn, showonote);
                    concatstring(payload, "\n", sizeof(payload));
                    concatstring(payload, line, sizeof(payload));
                }
                rpg_social_send(cq, kind, payload);
                return;
            }
            case SOC_FRIENDS:
            {
                char names[64][64];
                int n = rpg::friend_list(cq->name, names, 64);
                loopi(n)
                {
                    bool online = rpg_findclient(names[i]) != NULL;
                    int level = 1, lastseen = 0;
                    char cmap[64];
                    cmap[0] = '\0';
                    rpg::charinfo(names[i], &level, NULL, 0, cmap, sizeof(cmap), &lastseen);
                    char cls[32];
                    if(!rpg::classforname(names[i], cls, sizeof(cls))) copystring(cls, "-", sizeof(cls));
                    char last[32];
                    if(online) copystring(last, "Online", sizeof(last));
                    else rpg::fmt_timeago(lastseen, last, sizeof(last));
                    char line[256];
                    formatstring(line)("%s\x1f%d\x1f%s\x1f%d\x1f%s\x1f%s",
                        names[i], online ? 1 : 0,
                        online ? smapname : (cmap[0] ? cmap : "-"),
                        level, cls[0] ? cls : "-", last);
                    if(payload[0]) concatstring(payload, "\n", sizeof(payload));
                    concatstring(payload, line, sizeof(payload));
                }
                rpg_social_send(cq, kind, payload);
                return;
            }
            case SOC_WHO:
            {
                // Online, non-bot players; arg filters by zone substring.
                loopv(clients)
                {
                    clientinfo *m = clients[i];
                    if(!m || m->connectionState != CONNECTION_STATE_CONNECTED) continue;
                    if(m->state.ai.type != ai::AI_TYPE_NONE) continue; // bots are not players
                    if(!soc_contains_ci(smapname, arg)) continue;
                    int level = 1, lastseen = 0;
                    char cmap[64];
                    cmap[0] = '\0';
                    rpg::charinfo(m->name, &level, NULL, 0, cmap, sizeof(cmap), &lastseen);
                    char cls[32];
                    if(!rpg::classforname(m->name, cls, sizeof(cls))) copystring(cls, "-", sizeof(cls));
                    char line[256];
                    formatstring(line)("%s\0371\037%s\037%d\037%s\037Online",
                        m->name, smapname, level, cls[0] ? cls : "-");
                    if(payload[0]) concatstring(payload, "\n", sizeof(payload));
                    concatstring(payload, line, sizeof(payload));
                }
                rpg_social_send(cq, kind, payload);
                return;
            }
            case SOC_LOG:
            {
                int id = rpg::clan_of(cq->name);
                if(id <= 0) { rpg_social_send(cq, kind, ""); return; }
                char lines[30][256];
                int n = rpg::clan_loglist(id, lines, 30);
                loopi(n)
                {
                    // Stored "ts\x1factor\x1faction\x1ftarget" -> display
                    // "ago\x1factor\x1faction\x1ftarget" (client composes).
                    char *f0 = lines[i];
                    char *s1 = strchr(f0, '\x1f');
                    if(!s1) continue;
                    *s1 = '\0';
                    char ago[32];
                    rpg::fmt_timeago(atoi(f0), ago, sizeof(ago));
                    char disp[256];
                    formatstring(disp)("%s\x1f%s", ago, s1 + 1);
                    if(payload[0]) concatstring(payload, "\n", sizeof(payload));
                    concatstring(payload, disp, sizeof(payload));
                }
                rpg_social_send(cq, kind, payload);
                return;
            }
            case SOC_RANKS:
            {
                int id = rpg::clan_of(cq->name);
                if(id <= 0) { rpg_social_send(cq, kind, ""); return; }
                int n = rpg::clan_rankcount(id);
                loopi(n)
                {
                    char rn[32];
                    if(!rpg::clan_rankname(id, i, rn, sizeof(rn))) continue;
                    char line[128];
                    formatstring(line)("%d\x1f%s\x1f%d", i, rn, rpg::clan_rankprivs(id, i));
                    if(payload[0]) concatstring(payload, "\n", sizeof(payload));
                    concatstring(payload, line, sizeof(payload));
                }
                rpg_social_send(cq, kind, payload);
                return;
            }
            case SOC_IGNORE:
            {
                char names[64][64];
                int n = rpg::mutelist(cq->name, names, 64);
                loopi(n)
                {
                    char line[128];
                    formatstring(line)("%s\x1fmuted", names[i]);
                    if(payload[0]) concatstring(payload, "\n", sizeof(payload));
                    concatstring(payload, line, sizeof(payload));
                }
                n = rpg::blocklist(cq->name, names, 64);
                loopi(n)
                {
                    char line[128];
                    formatstring(line)("%s\037blocked", names[i]);
                    if(payload[0]) concatstring(payload, "\n", sizeof(payload));
                    concatstring(payload, line, sizeof(payload));
                }
                rpg_social_send(cq, kind, payload);
                return;
            }
            default: break;
        }
    }

    // Chat Phase B (protocol 281): one typed delivery for every channel.
    // type is a CHAT_MSG_* value; sender cn -1 = system line; tag rides
    // only on clan lines; inform only distinguishes whisper in/out.
    static void rpg_sendchat(clientinfo *to, int type, int sendercn, const char *tag, const char *text, int inform = 0)
    {
        if(!to || !text || !text[0]) return;
        sendf(to->clientnum, 1, "ri3ssi", N_RPG_CHAT, type, sendercn, tag ? tag : "", text, inform);
    }

    // Chat Phase B server flood mute: the client throttle (3 per 2 s)
    // is advisory, so the server enforces the same budget on every
    // chat-bearing packet (typed chat, legacy whisper/clan/team, and
    // N_TEXT world + slash lines on RPG maps). A 4th line inside the
    // window mutes chat for 30 s; the player is told once, dropped
    // lines during the mute get no reply (no flood amplification).
    // Returns true when the line may proceed.
    static bool rpg_chatfloodgate(clientinfo *cq)
    {
        if(!cq || cq->state.ai.type != ai::AI_TYPE_NONE) return true; // bots never chat
        if(totalmillis < cq->chatmuteduntil) return false;
        if(totalmillis - cq->chatwindow > 2000) { cq->chatwindow = totalmillis; cq->chatcount = 0; }
        if(++cq->chatcount > 3)
        {
            cq->chatmuteduntil = totalmillis + 30000;
            cq->chatcount = 0; cq->chatwindow = totalmillis;
            rpg_sendchat(cq, CHAT_MSG_SYSTEM, -1, "", "You are sending messages too quickly. Chat muted for 30 seconds.");
            conoutf("rpg: chat flood mute: %s muted 30s", cq->name);
            return false;
        }
        return true;
    }

    // Chat Phase B: World fan-out, shared by the typed packet and the
    // legacy N_TEXT path. Sender included (server inform copy, no
    // local echo); per-recipient mute filtering as before.
    static void rpg_worldsay(clientinfo *cq, const char *text)
    {
        if(!cq || !text || !text[0]) return;
        loopv(clients)
        {
            clientinfo *t = clients[i];
            if(t->state.ai.type != ai::AI_TYPE_NONE) continue;
            if(t != cq && t->state.state == CS_SPECTATOR) continue;
            if(t != cq && rpg::ismuted(t->name, cq->name)) continue;
            rpg_sendchat(t, CHAT_MSG_SAY, cq->clientnum, "", text);
        }
    }

    // Chat Phase B friend-online push: when a character enters the
    // world (connect or character switch), every online player who
    // has them friended gets a System-tab line plus a fresh friends
    // sync, so an open Friends window flips them online live.
    static void rpg_friendonline_push(clientinfo *cq)
    {
        if(!cq || !cq->name[0] || cq->state.ai.type != ai::AI_TYPE_NONE) return;
        rpg::events::emit(rpg::events::EV_FRIEND_ONLINE, cq->name);
        loopv(clients)
        {
            clientinfo *t = clients[i];
            if(t == cq || t->connectionState != CONNECTION_STATE_CONNECTED) continue;
            if(t->state.ai.type != ai::AI_TYPE_NONE || !t->name[0]) continue;
            if(!rpg::friend_is(t->name, cq->name)) continue;
            defformatstring(m)("%s has come online.", cq->name);
            rpg_sendchat(t, CHAT_MSG_SYSTEM, -1, "", m);
            rpg_social_sync(t, SOC_FRIENDS, "");
        }
    }

    // Clan-create result: System-tab line (as before) plus a push into
    // the clan window, so a rejection is visible where the player is
    // looking instead of only in chat behind the window.
    static void rpg_clanresult(clientinfo *cq, bool ok, const char *msg)
    {
        if(!cq || !msg) return;
        rpg_qmsg(cq, msg);
        rpg_toast(cq, ok, msg);
        string payload;
        formatstring(payload)("%d\x1f%s", ok ? 1 : 0, msg);
        rpg_social_send(cq, SOC_CLANRESULT, payload);
    }

    // WoW chat Phase 3 (Nov 25): whisper delivery. Shared by the
    // N_RPG_WHISPER packet handler and the /w fallback in rpg_chatcmd (raw
    // N_TEXT "/w ..."). Delivers a real server packet to the target
    // (inform=0) and an inform packet back to the sender (inform=1, the
    // CHAT_MSG_WHISPER_INFORM copy); the sender's line is never a local
    // echo. Failures go to the sender's System tab via rpg_qmsg.
    // Returns false when nothing was delivered.
    static bool rpg_whisper(clientinfo *cq, const char *target, const char *text)
    {
        if(!cq || !target || !target[0] || !text || !text[0]) return false;
        clientinfo *t = rpg_findclient(target);
        if(!t) { defformatstring(m)("No player named '%s' is online.", target); rpg_qmsg(cq, m); return false; }
        if(t == cq) { rpg_qmsg(cq, "You can't whisper yourself."); return false; }
        if(rpg::ismuted(t->name, cq->name) || rpg::isblocked(t->name, cq->name)) { rpg_qmsg(cq, "That player is not accepting whispers from you."); return false; }
        rpg_sendchat(t, CHAT_MSG_WHISPER, cq->clientnum, "", text, 0);
        rpg_sendchat(cq, CHAT_MSG_WHISPER_INFORM, t->clientnum, "", text, 1);
        return true;
    }

    // WoW chat Phase 3 (Nov 25): clan send. Shared by the N_RPG_CLANSAY
    // packet handler, the /g fallback in rpg_chatcmd, and the N_SAYTEAM
    // clan branch. Fans the line out as N_RPG_CLANCHAT to online clan
    // members only, sender included (inform copy). Not in a clan ->
    // false, no line printed here; the caller decides the feedback (the
    // packet path errors, the N_SAYTEAM path falls through to stock).
    // Dec 11: the sender gets the server copy too (inform model, like
    // whisper CHAT_MSG_WHISPER_INFORM in MaNGOS) and the client no longer
    // echoes locally, so a rejected clan line never shows as sent.
    static bool rpg_clansay(clientinfo *cq, const char *text)
    {
        if(!cq || !text || !text[0]) return false;
        int clanid = rpg::clan_of(cq->name);
        if(clanid <= 0) return false;
        string ctag; rpg::clan_tagof(cq->name, ctag);
        char names[32][64]; int n = rpg::clan_memberlist(clanid, names, NULL, 32);
        loopi(n)
        {
            clientinfo *t = rpg_findclient(names[i]);
            if(!t || t->state.state == CS_SPECTATOR) continue; // sender included: server inform copy
            if(rpg::ismuted(t->name, cq->name)) continue;
            rpg_sendchat(t, CHAT_MSG_GUILD, cq->clientnum, ctag, text);
        }
        return true;
    }

    // Party chat (Dec 22, protocol 286): typed CHAT_MSG_PARTY delivery.
    // Server validates the sender is in a party, fans out to party
    // members only, sender included (inform copy, no local echo), with
    // delivery-time mute/block filtering like clan. Flood mute is the
    // shared rpg_chatfloodgate at the packet handler. Not in a party ->
    // false; the caller sends the feedback line.
    static bool rpg_partysaychat(clientinfo *cq, const char *text)
    {
        if(!cq || !text || !text[0]) return false;
        rpg_party *p = rpg_findparty(cq->name);
        if(!p) return false;
        loopi(p->nmembers)
        {
            clientinfo *t = rpg_findclient(p->members[i]);
            if(!t || t->state.state == CS_SPECTATOR) continue; // sender included: server inform copy
            if(t != cq && (rpg::ismuted(t->name, cq->name) || rpg::isblocked(t->name, cq->name))) continue;
            rpg_sendchat(t, CHAT_MSG_PARTY, cq->clientnum, "", text);
        }
        return true;
    }

    static void rpg_syncquest(clientinfo *cq); // fwd for GM assist
    // GM support Phase 1 (protocol 282, Dec 12): bridge to the GM bot
    // service. Bot hosts on Ed's PC (formerly game masters); PC opens an
    // outbound SSH reverse tunnel to the VPS, so this server connects to
    // 127.0.0.1:GM_BRIDGE_PORT on the VPS and reaches the PC bot with no
    // inbound CGNAT path. Newline JSON, shared secret from env
    // GM_SHARED_SECRET, server name GM_SERVER_NAME. If the PC/bot is
    // down, tickets queue in memory (bounded) and flush on reconnect;
    // player is told support is delayed, never silently dropped.
    static ENetSocket rpg_gm_sock = ENET_SOCKET_NULL;
    static std::string rpg_gm_rx, rpg_gm_tx;
    static vector<char *> rpg_gm_queue;
    static int rpg_gm_nexttry = 0;
    // Ack/retry (Dec 12): every ticket carries a msgid and stays here
    // until the bot acks it; resent on reconnect and every 10s. Bot
    // dedupes by msgid. Replies reverse the same scheme (seen set).
    struct rpg_gm_unacked { std::string msgid, line; int lastsend; };
    static vector<rpg_gm_unacked> rpg_gm_unackedq;
    static vector<std::string> rpg_gm_seenreplies;
    static int rpg_gm_msgcounter = 0;
    static const char *rpg_gm_env(const char *k, const char *dflt)
    {
        const char *v = getenv(k);
        return v && v[0] ? v : dflt;
    }
    static std::string rpg_gm_jsonesc(const char *s)
    {
        std::string o;
        for(const char *p = s ? s : ""; *p; p++)
        {
            unsigned char c = *p;
            if(c == '"' || c == '\\') { o += '\\'; o += c; }
            else if(c == '\n') o += "\\n";
            else if(c < 0x20) { char b[8]; snprintf(b, sizeof(b), "\\u%04x", c); o += b; }
            else o += c;
        }
        return o;
    }
    static bool rpg_gm_jsonstr(const std::string &j, const char *key, std::string &out)
    {
        std::string pat = std::string("\"") + key + "\":";
        size_t i = j.find(pat);
        if(i == std::string::npos) return false;
        i += pat.size();
        while(i < j.size() && (j[i] == ' ' || j[i] == '\t')) i++;
        if(i >= j.size() || j[i] != '"') return false;
        i++; out.clear();
        for(; i < j.size() && j[i] != '"'; i++)
        {
            if(j[i] == '\\' && i + 1 < j.size())
            {
                i++;
                if(j[i] == 'n') out += '\n';
                else if(j[i] == 't') out += '\t';
                else out += j[i];
            }
            else out += j[i];
        }
        return true;
    }
    static int rpg_gm_jsonint(const std::string &j, const char *key, int dflt)
    {
        std::string pat = std::string("\"") + key + "\":";
        size_t i = j.find(pat);
        if(i == std::string::npos) return dflt;
        i += pat.size();
        while(i < j.size() && (j[i] == ' ' || j[i] == '\t')) i++;
        return atoi(j.c_str() + i);
    }
    static void rpg_gm_sendline(const std::string &line)
    {
        if(rpg_gm_sock == ENET_SOCKET_NULL)
        {
            if(rpg_gm_queue.length() < 100) rpg_gm_queue.add(newstring(line.c_str()));
            return;
        }
        rpg_gm_tx += line; rpg_gm_tx += '\n';
    }
    // GM replies are chunked to <=200 chars per packet: the client
    // string buffer is 260, and an over-long reply once desynced the
    // packet stream and disconnected the player (Dec 12). The bot
    // chunks too; this is the server-side guarantee for any sender.
    static void rpg_gm_sendreply(clientinfo *cq, int kind, int ticket, const std::string &text)
    {
        size_t pos = 0;
        if(text.empty()) { sendf(cq->clientnum, 1, "ri3s", N_RPG_GM, kind, ticket, ""); return; }
        while(pos < text.size())
        {
            size_t n = text.size() - pos;
            if(n > 200)
            {
                n = 200;
                size_t sp = text.rfind(' ', pos + n);
                if(sp != std::string::npos && sp > pos + 100) n = sp - pos;
            }
            std::string chunk = text.substr(pos, n);
            sendf(cq->clientnum, 1, "ri3s", N_RPG_GM, kind, ticket, chunk.c_str());
            pos += n;
            while(pos < text.size() && text[pos] == ' ') pos++;
        }
    }
    static void rpg_gm_handle(const std::string &j)
    {
        std::string secret, type, character, text, action, msgid;
        if(!rpg_gm_jsonstr(j, "secret", secret) || secret != rpg_gm_env("GM_SHARED_SECRET", ""))
        {
            conoutf("rpg: gm bridge msg REFUSED bad secret (len %d)", (int)j.size());
            return;
        }
        rpg_gm_jsonstr(j, "msgid", msgid);
        rpg_gm_jsonstr(j, "type", type);
        rpg_gm_jsonstr(j, "character", character);
        rpg_gm_jsonstr(j, "text", text);
        int ticket = rpg_gm_jsonint(j, "ticket", 0);
        if(type == "gm_ack")
        {
            loopvrev(rpg_gm_unackedq) if(rpg_gm_unackedq[i].msgid == msgid) rpg_gm_unackedq.remove(i);
            return;
        }
        if(!msgid.empty() && (type == "gm_reply" || type == "gm_assist"))
        {
            // ack every copy, handle only the first (bot retries until ack)
            std::string ack = std::string("{\"type\":\"gm_ack\",\"server\":\"") +
                rpg_gm_jsonesc(rpg_gm_env("GM_SERVER_NAME", "world")) +
                "\",\"msgid\":\"" + rpg_gm_jsonesc(msgid.c_str()) +
                "\",\"secret\":\"" + rpg_gm_jsonesc(rpg_gm_env("GM_SHARED_SECRET", "")) + "\"}";
            rpg_gm_tx += ack; rpg_gm_tx += '\n';
            loopv(rpg_gm_seenreplies) if(rpg_gm_seenreplies[i] == msgid) return;
            rpg_gm_seenreplies.add(msgid);
            if(rpg_gm_seenreplies.length() > 200) rpg_gm_seenreplies.remove(0);
        }
        clientinfo *cq = character.empty() ? NULL : rpg_findclient(character.c_str());
        conoutf("rpg: gm bridge msg type=%s character=%s ticket=%d online=%d",
                type.c_str(), character.c_str(), ticket, cq ? 1 : 0);
        if(!cq) return;
        if(type == "gm_reply")
        {
            rpg_gm_sendreply(cq, 2, ticket, text);
        }
        else if(type == "gm_assist")
        {
            rpg_gm_jsonstr(j, "action", action);
            // Whitelist re-validated server-side; nothing else executes.
            if(action == "unstuck_village")
            {
                sendf(cq->clientnum, 1, "ri3s", N_RPG_GM, 3, ticket,
                      "Moving you to the village spawn.");
                conoutf("rpg: gm assist unstuck_village for %s ticket %d", cq->name, ticket);
            }
            else if(action == "refresh_quest")
            {
                rpg_syncquest(cq);
                sendf(cq->clientnum, 1, "ri3s", N_RPG_GM, 2, ticket,
                      "Your quest objectives have been refreshed.");
                conoutf("rpg: gm assist refresh_quest for %s ticket %d", cq->name, ticket);
            }
            else if(action == "restore_item")
            {
                std::string item; rpg_gm_jsonstr(j, "item", item);
                int count = rpg_gm_jsonint(j, "count", 1);
                if(count < 1) count = 1; if(count > 20) count = 20; // cap
                defformatstring(ad)("ticket=%d action=restore_item item=%s count=%d", ticket, item.c_str(), count);
                if(!rpg_gm_jsonint(j, "verified", 0))
                    conoutf("rpg: gm assist REFUSED unverified restore ticket %d", ticket);
                else if(rpg::gm_grant_once(ticket, cq->name, "restore_item", ad))
                {
                    if(rpg::additem(cq->name, item.c_str(), count))
                    {
                        rpg_syncinv(cq);
                        sendf(cq->clientnum, 1, "ri3s", N_RPG_GM, 2, ticket, "Verified in logs. Your item has been restored.");
                    }
                    else sendf(cq->clientnum, 1, "ri3s", N_RPG_GM, 2, ticket, "Restore verified but your bag is full. Free a slot and reply here.");
                }
                else sendf(cq->clientnum, 1, "ri3s", N_RPG_GM, 2, ticket, "That restore was already granted for this ticket.");
            }
            else if(action == "grant_embers")
            {
                int amount = rpg_gm_jsonint(j, "amount", 0);
                if(amount < 1) amount = 0; if(amount > 100) amount = 100; // cap: one BG win
                defformatstring(ad)("ticket=%d action=grant_embers amount=%d", ticket, amount);
                if(!amount || !rpg_gm_jsonint(j, "verified", 0))
                    conoutf("rpg: gm assist REFUSED unverified embers ticket %d", ticket);
                else if(rpg::gm_grant_once(ticket, cq->name, "grant_embers", ad))
                {
                    int total = rpg::addembers(cq->name, amount);
                    if(total >= 0) sendf(cq->clientnum, 1, "ri2", N_RPG_EMBERS, total);
                    sendf(cq->clientnum, 1, "ri3s", N_RPG_GM, 2, ticket, "Verified in logs. Your missing Embers have been granted.");
                }
                else sendf(cq->clientnum, 1, "ri3s", N_RPG_GM, 2, ticket, "Those Embers were already granted for this ticket.");
            }
            else conoutf("rpg: gm assist REFUSED unknown action '%s'", action.c_str());
        }
    }
    static void rpg_gm_tick()
    {
        if(rpg_gm_sock == ENET_SOCKET_NULL)
        {
            if(totalmillis < rpg_gm_nexttry) return;
            rpg_gm_nexttry = totalmillis + 5000;
            ENetSocket s = enet_socket_create(ENET_SOCKET_TYPE_STREAM);
            if(s == ENET_SOCKET_NULL) return;
            ENetAddress addr;
            addr.host = ENET_HOST_TO_NET_32(0x7F000001);
            addr.port = atoi(rpg_gm_env("GM_BRIDGE_PORT", "17171"));
            // Blocking connect to localhost tunnel: instant success or instant
            // refuse. Nonblocking connect + immediate send failed every time,
            // destroying the socket and retrying every 5s forever (Dec 12).
            if(enet_socket_connect(s, &addr) < 0) { enet_socket_destroy(s); return; }
            enet_socket_set_option(s, ENET_SOCKOPT_NONBLOCK, 1);
            rpg_gm_sock = s;
            // hello so the bot learns this server name on this connection
            std::string hello = std::string("{\"type\":\"gm_hello\",\"server\":\"") +
                rpg_gm_jsonesc(rpg_gm_env("GM_SERVER_NAME", "world")) +
                "\",\"secret\":\"" + rpg_gm_jsonesc(rpg_gm_env("GM_SHARED_SECRET", "")) + "\"}";
            rpg_gm_tx = hello + "\n" + rpg_gm_tx;
            loopv(rpg_gm_queue) { rpg_gm_tx += rpg_gm_queue[i]; rpg_gm_tx += '\n'; delete[] rpg_gm_queue[i]; }
            rpg_gm_queue.setsize(0);
            loopv(rpg_gm_unackedq) { rpg_gm_tx += rpg_gm_unackedq[i].line; rpg_gm_tx += '\n'; rpg_gm_unackedq[i].lastsend = totalmillis; }
            if(rpg_gm_unackedq.length()) conoutf("rpg: gm bridge resent %d unacked ticket(s)", rpg_gm_unackedq.length());
            // Server log only, throttled: dedicated stdout, never client System tab.
            static int rpg_gm_lastlog = -300000;
            if(totalmillis - rpg_gm_lastlog >= 300000)
            {
                rpg_gm_lastlog = totalmillis;
                conoutf("rpg: gm bridge connecting to 127.0.0.1:%d as %s",
                        addr.port, rpg_gm_env("GM_SERVER_NAME", "world"));
            }
        }
        loopv(rpg_gm_unackedq) if(totalmillis - rpg_gm_unackedq[i].lastsend >= 10000)
        {
            rpg_gm_tx += rpg_gm_unackedq[i].line; rpg_gm_tx += '\n';
            rpg_gm_unackedq[i].lastsend = totalmillis;
            conoutf("rpg: gm bridge retry unacked ticket msgid=%s", rpg_gm_unackedq[i].msgid.c_str());
        }
        if(!rpg_gm_tx.empty())
        {
            ENetBuffer buf; buf.data = (void *)rpg_gm_tx.data(); buf.dataLength = rpg_gm_tx.size();
            int n = enet_socket_send(rpg_gm_sock, NULL, &buf, 1);
            if(n > 0) rpg_gm_tx.erase(0, n);
            else if(n < 0) { conoutf("rpg: gm bridge send failed, reconnecting; %d unacked kept", rpg_gm_unackedq.length()); enet_socket_destroy(rpg_gm_sock); rpg_gm_sock = ENET_SOCKET_NULL; rpg_gm_tx.clear(); return; }
        }
        // ENet receive returns 0 on would-block too, so only recv when
        // readable; 0 then really means the bot closed the connection.
        enet_uint32 waitcond = ENET_SOCKET_WAIT_RECEIVE;
        if(enet_socket_wait(rpg_gm_sock, &waitcond, 0) < 0 || !(waitcond & ENET_SOCKET_WAIT_RECEIVE)) return;
        char tmp[8192];
        ENetBuffer buf; buf.data = tmp; buf.dataLength = sizeof(tmp);
        int n = enet_socket_receive(rpg_gm_sock, NULL, &buf, 1);
        if(n > 0)
        {
            rpg_gm_rx.append(tmp, n);
            size_t pos;
            while((pos = rpg_gm_rx.find('\n')) != std::string::npos)
            {
                std::string line = rpg_gm_rx.substr(0, pos);
                rpg_gm_rx.erase(0, pos + 1);
                if(!line.empty()) rpg_gm_handle(line);
            }
            if(rpg_gm_rx.size() > 65536) rpg_gm_rx.clear();
        }
        else if(n == 0)
        {
            enet_socket_destroy(rpg_gm_sock); rpg_gm_sock = ENET_SOCKET_NULL; rpg_gm_rx.clear();
        }
    }
    static void rpg_gm_ticket(clientinfo *cq, int kind, int ticket, const char *text)
    {
        if(!cq || !cq->account[0])
        {
            if(cq) sendf(cq->clientnum, 1, "ri3s", N_RPG_GM, 2, 0,
                         "Log in first, then speak to GM Jarvis.");
            return;
        }
        int level = 0, xp = 0; rpg::getstats(cq->name, level, xp);
        char arch[64] = ""; rpg::chararchetype(cq->name, arch, sizeof(arch));
        string ctag; rpg::clan_tagof(cq->name, ctag);
        std::vector<rpg::questpoolentry> qe(rpg::questdefcount());
        int nq = qe.empty() ? 0 : rpg::questpool(cq->name, rpg::QUESTPOOL_ACTIVE, &qe[0], (int)qe.size());
        std::string quests = "[";
        loopi(nq) { char qb[96]; snprintf(qb, sizeof(qb), "%s{\"qid\":%d,\"stage\":%d,\"have\":%d,\"need\":%d}",
                     i ? "," : "", qe[i].qid, qe[i].stage, qe[i].have, qe[i].need); quests += qb; }
        quests += "]";
        char snap[1536];
        snprintf(snap, sizeof(snap),
            "{\"level\":%d,\"xp\":%d,\"class\":\"%s\",\"map\":\"%s\",\"x\":%.1f,\"y\":%.1f,\"z\":%.1f,"
            "\"health\":%d,\"copper\":%d,\"embers\":%d,\"clan\":\"%s\",\"protocol\":%d,\"time\":%d,\"active_quests\":%s}",
            level, xp, rpg_gm_jsonesc(arch).c_str(), rpg_gm_jsonesc(smapname).c_str(),
            cq->state.o.x, cq->state.o.y, cq->state.o.z, cq->state.health,
            rpg::getcopper(cq->name), rpg::getembers(cq->name), rpg_gm_jsonesc(ctag).c_str(),
            PROTOCOL_VERSION, (int)time(NULL), quests.c_str());
        char msgidb[96]; snprintf(msgidb, sizeof(msgidb), "%s-%d-%d",
            rpg_gm_env("GM_SERVER_NAME", "world"), (int)time(NULL), ++rpg_gm_msgcounter);
        std::string j = std::string("{\"type\":\"gm_ticket\",\"msgid\":\"") + msgidb + "\",\"server\":\"" +
            rpg_gm_jsonesc(rpg_gm_env("GM_SERVER_NAME", "world")) +
            "\",\"secret\":\"" + rpg_gm_jsonesc(rpg_gm_env("GM_SHARED_SECRET", "")) +
            "\",\"account\":\"" + rpg_gm_jsonesc(cq->account) +
            "\",\"character\":\"" + rpg_gm_jsonesc(cq->name) +
            "\",\"kind\":\"" + (kind == 1 ? "bug" : kind == 2 ? "close" : "question") +
            "\",\"ticket\":" + std::to_string(ticket) +
            ",\"text\":\"" + rpg_gm_jsonesc(text) +
            "\",\"snapshot\":" + snap + "}";
        if(rpg_gm_unackedq.length() < 100)
        {
            rpg_gm_unacked u; u.msgid = msgidb; u.line = j; u.lastsend = totalmillis;
            rpg_gm_unackedq.add(u);
        }
        else conoutf("rpg: gm bridge unacked queue FULL, ticket from %s not retryable", cq->account);
        bool queued = rpg_gm_sock == ENET_SOCKET_NULL;
        // No immediate auto-ack (Ed Dec 13): GM Jarvis replies
        // instantly, so a "Message received" line before every reply
        // was pure fluff. The offline/queued notice below stays --
        // that one tells the player something they don't know.
        rpg_gm_sendline(j);
        conoutf("rpg: gm ticket from %s/%s kind=%d queued=%d", cq->account, cq->name, kind, queued ? 1 : 0);
        if(queued) sendf(cq->clientnum, 1, "ri3s", N_RPG_GM, 4, ticket,
                         "Support bot is offline right now. Your ticket is queued and will be sent when it returns.");
    }

    static void rpg_syncquest(clientinfo *cq); // quest engine v2, defined below
    static void rpg_syncbuffs(clientinfo *cq); // bundle: active buff sync, defined below
    static void rpg_spawnchampion(clientinfo *cq); // defined with the mob spawns below
    void rpg_respond(clientinfo *cq, int idx); // quest engine v2, defined below
    void rpg_talk(clientinfo *cq, int npcidx); // quest engine v2, defined below
    #ifdef CLIENT
    void rpggrantxp_cmd(tagval *args, int numargs)
    {
        if(numargs < 2) { conoutf("usage: rpggrantxp <name> <amount>"); return; }
        if(!rpg::connected()) { conoutf("rpggrantxp: character database is not open"); return; }
        bool leveled = false;
        int newlevel = rpg::awardxp(args[0].getstr(), args[1].getint(), &leveled);
        if(newlevel < 0) { conoutf("rpggrantxp: no character named '%s'", args[0].getstr()); return; }
        conoutf("rpggrantxp: %s +%d xp (level %d)", args[0].getstr(), args[1].getint(), newlevel);
        if(leveled)
        {
            sendservmsgf("\f2%s \f7reached RPG level \f2%d!", args[0].getstr(), newlevel);
            loopv(clients) if(clients[i]->state.ai.type == ai::AI_TYPE_NONE && !strcmp(clients[i]->name, args[0].getstr()))
            {
                clientinfo *lc = clients[i];
                rpg_syncinv(lc); // refresh level/xp on the client sheet
                if(rpg::mapactive(smapname)) // max HP follows the formula; keep current HP
                {
                    int maxhp = rpg::stat_maxhp(newlevel, rpg::buffbonus(lc->name, rpg::ATTR_VITALITY) + rpg::gearbonus(lc->name, rpg::ATTR_VITALITY)) + rpg::maxhpbonusvalue(lc->name); // Phase 2: Vitality buff
                    if(lc->state.health > maxhp) lc->state.health = maxhp;
                    lc->state.maxhealth = maxhp;
                    sendf(lc->clientnum, 1, "ri2", N_RPG_HPMAX, maxhp);
                }
            }
        }
    }
    COMMANDN(rpggrantxp, rpggrantxp_cmd, "siV");
    #endif

    // --- RPG: Shattered Shield ability layer (milestone step 3, additive; see src/rpg) ---
    // TEST-ONLY helpers for the scripted harness. Harmless in production: they
    // use the same spawn path as the game modes. Not part of the shipped design.
    void makeInfected(clientinfo *victim, int infectionType, bool forceNetworking); // defined below
    #ifdef CLIENT
    void rpgmana_cmd(tagval *args, int numargs)
    {
        if(numargs < 1) { conoutf("usage: rpgmana_sv <name>"); return; }
        int mana = 0, maxmana = 0;
        if(!rpg::getmana(args[0].getstr(), mana, maxmana)) { conoutf("rpgmana: no session for '%s'", args[0].getstr()); return; }
        conoutf("rpgmana: %s -- %d/%d", args[0].getstr(), mana, maxmana);
    }
    COMMANDN(rpgmana_sv, rpgmana_cmd, "sV");
    #endif

    // TEST-ONLY HP pin for rpgspawnmonster <hp>: applied inside sendspawn
    // (after spawnstate resets health to the monster-type default), so the
    // broadcast N_SPAWNSTATE carries the requested HP. One-shot per spawn.
    static int rpg_testspawn_cn = -1, rpg_testspawn_hp = 0;
    static int rpg_testforcerange_srv = 0; // TEST-ONLY: bypass server range check
    extern void sendspawn(clientinfo *ci); // defined below; re-broadcasts after test position is set

    // Spawn one monster parked on the casting player's feet (optional hp
    // override for deterministic tests). Uses the mode spawn path
    // (aiman::addai + makeInfected); the normal reinitai/spawn pipeline
    // broadcasts it on the next serverupdate.
    #ifdef CLIENT
    void rpgspawnmonster_cmd(tagval *args, int numargs)
    {
        if(!rpg::connected()) { conoutf("rpgspawnmonster: character database is not open"); return; }
        int hp = numargs >= 1 ? args[0].getint() : 0; // >0 pins an override; 0/absent = type default
        clientinfo *caster = NULL;
        loopv(clients)
        {
            clientinfo *ci = clients[i];
            if((ci->connectionState == CONNECTION_STATE_CONNECTED || ci->local) && ci->state.ai.type == ai::AI_TYPE_NONE && ci->state.state == CS_ALIVE) { caster = ci; break; }
        }
        if(!caster) { conoutf("rpgspawnmonster: no live player to spawn next to"); return; }
        clientinfo *mi = aiman::addai(50, -1, ai::AI_TYPE_MONSTER);
        if(!mi) { conoutf("rpgspawnmonster: no free AI slot"); return; }
        makeInfected(mi, monster::getRandomType(), false);
        copystring(mi->name, monster::getMonsterType(mi->state.getMonsterType()).classInfo.name, MAXNAMELEN+1);
        mi->state.state = CS_ALIVE;
        // Run the normal spawn pipeline (reassign/respawn wipes position to
        // sentinel, sendspawn broadcasts). Then set the test position and
        // re-broadcast so clients get the correct position + HP.
        if(hp > 0) { rpg_testspawn_cn = mi->clientnum; rpg_testspawn_hp = hp; }
        aiman::reinitai(mi);
        // fallback: if sendspawn did not consume the pin, apply directly
        if(rpg_testspawn_cn == mi->clientnum)
        {
            mi->state.maxhealth = mi->state.health = rpg_testspawn_hp;
            rpg_testspawn_cn = -1; rpg_testspawn_hp = 0;
        }
        float dist = numargs >= 2 ? max(args[1].getfloat(), 0.0f) : 0.0f;
        mi->state.o = caster->state.o; // TEST-ONLY: spawn at caster
        if(dist > 0.0f) mi->state.o.add(vec(0, dist, 0)); // +Y in front of test player (yaw 0)
        // Re-broadcast with the test position (the sendspawn in reinitai went out
        // before the position was set). Re-set the HP pin (one-shot) so the
        // second sendspawn also applies the override.
        if(hp > 0) { rpg_testspawn_cn = mi->clientnum; rpg_testspawn_hp = hp; }
        sendspawn(mi);
        conoutf("rpgspawnmonster: '%s' (hp %d) at caster '%s'", mi->name, mi->state.health, caster->name);
    }
    COMMANDN(rpgspawnmonster, rpgspawnmonster_cmd, "iV");
    #endif
    // TEST-ONLY godmode for targeting proofs (server console only). When on,
    // monsters cannot damage players. Does not affect monster-vs-monster or PvP.
    static bool rpg_testgod = false;
    #ifdef CLIENT
    void rpgtestgod_cmd(tagval *args, int numargs)
    {
        rpg_testgod = numargs >= 1 ? args[0].getint() != 0 : !rpg_testgod;
        conoutf("rpgtestgod: %s", rpg_testgod ? "ON" : "OFF");
    }
    ICOMMAND(rpgtestforcerangesrv, "i", (int *v), { rpg_testforcerange_srv = *v ? 1 : 0; conoutf("rpgtestforcerangesrv: %s", rpg_testforcerange_srv ? "ON" : "OFF"); });
    // Crafting Phase 2 (test-only): dump every connected character's active buffs to the
    // server log, so headless harnesses can verify apply/refresh/stack/death/logout/expiry
    // without a HUD buff display (which is out of Phase 2 scope).
    ICOMMAND(rpgbuffinfo, "", (), {
        loopv(clients) if(clients[i]->connectionState == CONNECTION_STATE_CONNECTED && clients[i]->state.ai.type == ai::AI_TYPE_NONE)
        {
            int attrs[8]; int mags[8]; int secs[8];
            int n = rpg::bufflist(clients[i]->name, attrs, mags, secs, 8);
            if(n <= 0) { conoutf("rpgbuffinfo: '%s' has no active buffs", clients[i]->name); continue; }
            loopj(n) conoutf("rpgbuffinfo: '%s' %s +%d (%ds left)", clients[i]->name, rpg::attrname(attrs[j]), mags[j], secs[j]);
        }
    });
    COMMANDN(rpgtestgod, rpgtestgod_cmd, "iV");
    #endif
    // TEST-ONLY LoS diagnostic (Oct 21): reports the old single-ray vs new
    // multi-ray LoS check against the nearest live monster. Proves the
    // terrain-bump fix: old ray (eye+12 -> feet+4) vs new (any of +4/+14/+24).
    #ifdef CLIENT
    void rpgtestlos_cmd(tagval *args, int numargs)
    {
        if(!rpg::connected()) { conoutf("rpgtestlos: character database is not open"); return; }
        clientinfo *caster = NULL;
        conoutf("rpgtestlos: scanning %d clients", clients.length());
        loopv(clients)
        {
            clientinfo *ci = clients[i];
            conoutf("rpgtestlos: client %d name='%s' local=%d conn=%d aitype=%d state=%d",
                    ci->clientnum, ci->name, ci->local ? 1 : 0, ci->connectionState,
                    ci->state.ai.type, ci->state.state);
            if((ci->connectionState == CONNECTION_STATE_CONNECTED || ci->local) && ci->state.ai.type == ai::AI_TYPE_NONE && ci->state.state == CS_ALIVE) { caster = ci; break; }
        }
        if(!caster) { conoutf("rpgtestlos: no live player"); return; }
        clientinfo *best = NULL; float bestd = 1e9f;
        loopv(clients)
        {
            clientinfo *t = clients[i];
            if(t == caster || t->state.ai.type != ai::AI_TYPE_MONSTER) continue;
            if(t->state.state != CS_ALIVE || t->state.health <= 0) continue;
            vec d(t->state.o); d.sub(caster->state.o);
            float dist = d.magnitude();
            if(dist < bestd) { bestd = dist; best = t; }
        }
        if(!best) { conoutf("rpgtestlos: no live monster"); return; }
        // Old single-ray check (eye+12 -> feet+4)
        vec from(caster->state.o); from.z += 12.0f;
        vec to_old(best->state.o); to_old.z += 4.0f;
        vec hitpos;
        bool old_clear = raycubelos(from, to_old, hitpos);
        // New multi-ray check (individual heights)
        static const float heights[3] = { 4.0f, 14.0f, 24.0f };
        bool new_heights[3] = { false, false, false };
        loopi(3)
        {
            vec to(best->state.o); to.z += heights[i];
            new_heights[i] = raycubelos(from, to, hitpos);
        }
        bool new_clear = new_heights[0] || new_heights[1] || new_heights[2];
        conoutf("rpgtestlos: '%s' at %.1fu | OLD single-ray: %s | NEW +4:%s +14:%s +24:%s => %s",
                best->name, bestd,
                old_clear ? "CLEAR" : "BLOCKED",
                new_heights[0] ? "clear" : "BLOCKED",
                new_heights[1] ? "clear" : "BLOCKED",
                new_heights[2] ? "clear" : "BLOCKED",
                new_clear ? "CLEAR" : "BLOCKED");
        conoutf("rpgtestlos: caster at (%.1f, %.1f, %.1f) target at (%.1f, %.1f, %.1f)",
                caster->state.o.x, caster->state.o.y, caster->state.o.z,
                best->state.o.x, best->state.o.y, best->state.o.z);
    }
    COMMANDN(rpgtestlos, rpgtestlos_cmd, "V");
    #endif
    // --- RPG: Shattered Shield inventory (milestone step 4, additive; see src/rpg) ---
    static void rpg_syncinv(clientinfo *cq); // defined with the other inventory ops below
    // TEST-ONLY debug commands (server console only, like rpgspawnmonster).
    #ifdef CLIENT
    void rpggive_cmd(tagval *args, int numargs)
    {
        if(numargs < 2 || !rpg::connected()) { conoutf("usage: rpggive <name> <itemid> [count]"); return; }
        const char *name = args[0].getstr(), *itemid = args[1].getstr();
        int count = numargs >= 3 ? max(args[2].getint(), 1) : 1;
        if(rpg::additem(name, itemid, count))
        {
            conoutf("rpggive: %s +%d %s", name, count, itemid);
            loopv(clients) if(clients[i]->state.ai.type == ai::AI_TYPE_NONE && !strcmp(clients[i]->name, name)) rpg_syncinv(clients[i]);
        }
        else conoutf("rpggive: failed (unknown item or character)");
    }
    COMMANDN(rpggive, rpggive_cmd, "ssiV");
    #endif
    // TEST-ONLY (fixed slots, Dec 1): print the server-side inventory
    // slots for a character, exactly as getinventory emits them (slot
    // order, occupied slots only). No gameplay effect.
    #ifdef CLIENT
    void rpgtestinvdump_cmd(tagval *args, int numargs)
    {
        if(numargs < 1 || !rpg::connected()) { conoutf("usage: rpgtestinvdump <name>"); return; }
        const char *name = args[0].getstr();
        rpg::itemstack inv[rpg::BAG_SLOTS]; int n = 0;
        if(!rpg::getinventory(name, inv, rpg::BAG_SLOTS, n)) { conoutf("rpgtestinvdump: no inventory for '%s'", name); return; }
        int occupied = 0;
        loopi(n) if(inv[i].item >= 0) occupied++;
        char line[2048];
        formatstring(line)("rpgtestinvdump: %s [%d/48]", name, occupied);
        loopi(n)
        {
            if(inv[i].item < 0) continue; // empty slot: a gap, nothing to print
            defformatstring(e)(" %d:%s x%d", i, rpg::item(inv[i].item).id, inv[i].count);
            concatstring(line, e, 2048);
        }
        conoutf("%s", line);
    }
    COMMANDN(rpgtestinvdump, rpgtestinvdump_cmd, "sV");
    #endif
    #ifdef CLIENT
    void rpgforceloot_cmd(tagval *args, int numargs)
    {
        if(numargs < 1 || !rpg::connected()) { conoutf("usage: rpgforceloot <itemid> [dist_ahead]"); return; }
        int id = rpg::finditem(args[0].getstr());
        if(id < 0) { conoutf("rpgforceloot: unknown item"); return; }
        float dist = numargs >= 2 ? args[1].getfloat() : 0;
        clientinfo *caster = NULL;
        loopv(clients)
        {
            clientinfo *ci = clients[i];
            if((ci->connectionState == CONNECTION_STATE_CONNECTED || ci->local) && ci->state.ai.type == ai::AI_TYPE_NONE && ci->state.state == CS_ALIVE) { caster = ci; break; }
        }
        if(!caster) { conoutf("rpgforceloot: no live player"); return; }
        vec ahead;
        // test-only: read the local player's facing (in-process listen server)
        vecfromyawpitch(game::player1 ? game::player1->yaw : 0, 0, 1, 0, ahead);
        float dx = caster->state.o.x + ahead.x*dist, dy = caster->state.o.y + ahead.y*dist;
        int idx = rpg::spoilloot(id, dx, dy, caster->state.o.z, caster->name);
        rpg::setlootborn(idx, totalmillis);
        sendfnear(vec(dx, dy, caster->state.o.z), RPG_NEAR_RADIUS, 1, -1, "ri6", N_RPG_LOOT, idx, id,
                  int(dx*DMF), int(dy*DMF), int(caster->state.o.z*DMF));
        conoutf("rpgforceloot: drop #%d (%s) at '%s' (%.1f ahead)", idx, rpg::itemname(id), caster->name, dist);
    }
    COMMANDN(rpgforceloot, rpgforceloot_cmd, "sfV");
    #endif
    // TEST-ONLY (fenced): force the next melee ability cast to crit, so the
    // crit multiplier is harness-observable without hundreds of casts at 5.5%.
    // Never game code: the server roll is the real path; this just pins it.
    static bool rpg_forcecrit = false;
    #ifdef CLIENT
    void rpgforcecrit_cmd() { rpg_forcecrit = true; conoutf("rpgforcecrit: next melee cast will crit"); }
    COMMANDN(rpgforcecrit, rpgforcecrit_cmd, "");
    #endif
    // Drives the REAL server dodamage() with a monster as the attacker, so the armor
    // hook is exercised through the genuine code path (only the monster's decision
    // to attack is scripted; the damage math, armor absorption and sync are real).
    #ifdef CLIENT
    void rpgmonsterdmg_cmd(tagval *args, int numargs)
    {
        if(numargs < 2 || !rpg::connected()) { conoutf("usage: rpgmonsterdmg <name> <amount>"); return; }
        const char *name = args[0].getstr();
        int amount = max(args[1].getint(), 1);
        clientinfo *victim = NULL, *monster = NULL;
        loopv(clients)
        {
            clientinfo *ci = clients[i];
            if(ci->state.ai.type == ai::AI_TYPE_NONE && !strcmp(ci->name, name) && ci->state.state == CS_ALIVE) victim = ci;
            if(ci->state.ai.type == ai::AI_TYPE_MONSTER && ci->state.state == CS_ALIVE && !monster) monster = ci;
        }
        if(!victim) { conoutf("rpgmonsterdmg: no live player '%s'", name); return; }
        if(!monster) { conoutf("rpgmonsterdmg: no live monster (spawn one with rpgspawnmonster first)"); return; }
        int hpbefore = victim->state.health;

        vec push(0, 0, 0);

        bool savegod = rpg_testgod; rpg_testgod = false; // explicit test damage bypasses god mode

        dodamage(victim, monster, amount, WEAP_FIST, push, false);

        rpg_testgod = savegod;
        conoutf("rpgmonsterdmg: '%s' %d -> %d hp (raw %d)", name, hpbefore, victim->state.health, amount);
    }
    COMMANDN(rpgmonsterdmg, rpgmonsterdmg_cmd, "siV");
    #endif
    // TEST-ONLY: dump player + loot positions for the walk-over diagnostic.
    #ifdef CLIENT
    void rpgwhere_cmd(tagval *args, int numargs)
    {
        loopv(clients)
        {
            clientinfo *ci = clients[i];
            if(ci->state.ai.type != ai::AI_TYPE_NONE) continue;
            conoutf("rpgwhere: player '%s' at (%.1f, %.1f, %.1f) state %d", ci->name, ci->state.o.x, ci->state.o.y, ci->state.o.z, ci->state.state);
        }
        rpg::lootdrop drops[64]; int nd = 0;
        rpg::getlootdrops(drops, 64, nd);
        loopi(nd) conoutf("rpgwhere: drop #%d (%s) at (%.1f, %.1f, %.1f)", drops[i].idx, rpg::itemname(drops[i].item), drops[i].x, drops[i].y, drops[i].z);
        if(game::player1) conoutf("rpgwhere: client player1 at (%.1f, %.1f, %.1f) yaw %.1f", game::player1->o.x, game::player1->o.y, game::player1->o.z, game::player1->yaw);
    }
    COMMANDN(rpgwhere, rpgwhere_cmd, "V");
    #endif

    void resetitems()
    {
        mcrc = 0;
        ments.setsize(0);
        sents.setsize(0);
        //cps.reset();
    }

#ifdef CLIENT
    bool serveroption(const char *arg)
    {
        if(arg[0]=='-') switch(arg[1])
        {
            case 'n': setsvar("serverdesc", &arg[2]); return true;
            case 'y': setsvar("serverpass", &arg[2]); return true;
            case 'p': setsvar("adminpass", &arg[2]); return true;
            case 'g': setvar("serverbotlimit", atoi(&arg[2])); return true;
        }
        return false;
    }
#endif
    
    static void rpg_levelup_broadcast(const rpg::events::event &ev, void *);

    void serverinit()
    {
        smapname[0] = '\0';
        resetitems();
        auth::init();
        // --- RPG: Shattered Shield persistence (milestone steps 1+2, additive; see src/rpg) ---
        rpg::init();
        // Event bus (Godot item 5): init-time subscribers. clear()
        // first so a server restart in-process never double-registers.
        rpg::events::clear();
        rpg::events::subscribe(rpg::events::EV_LEVEL_UP, rpg_levelup_broadcast);
        // --- RPG: content data layer (crafting build step 0): items + loot from data/rpg ---
        rpg::loadcontent();
        // --- Battleground instances (Dec 7, 2026): startup map/mode ---
        // A dedicated BG instance sets map/mode in its server.lua; load it
        // now so the instance is on its battleground in its mode before the
        // first client connects (finishConnect only rotates when no map is
        // loaded, and the default would be rpg_01). Without a startup map
        // this does nothing, so the RPG world server behaves exactly as
        // before. If the mode is not a battleground mode, infer it from
        // the map name so a BG map never starts in a non-BG mode.
        if(startmap[0])
        {
            int mode = startmode;
            if(!bg_isbgmode(mode))
            {
                if(!strcmp(startmap, "ctf_twinkeeps_b1")) mode = BG_MODE_CTF;
                else if(!strcmp(startmap, "koth_riverbend_b1")) mode = BG_MODE_KOTH;
                else if(!strcmp(startmap, "tff_craterbattlefield_b1")) mode = BG_MODE_TFF;
                else if(!m_valid(mode)) mode = DEFAULT_MODE;
            }
            conoutf("startup map: %s mode %d", startmap, mode);
            changemap(startmap, mode);
        }
        // Quest load fix (Oct 26, 2026): quests are NOT loaded here. At init
        // the NPC table is still empty, so ss_quest_giver lookups always
        // failed and the old done guard then blocked every retry. Quests
        // load at map change instead, after loadnpcs (see changemap below).
    }

    int numclients(int exclude = -1, bool nospec = true, bool noai = true, bool priv = false)
    {
        int n = 0;
        loopv(clients)
        {
            clientinfo *ci = clients[i];
            if(ci->clientnum!=exclude && (!nospec || ci->state.state!=CS_SPECTATOR || (priv && (ci->privilege >= PRIV_MASTER || ci->local))) && (!noai || ci->state.ai.type == ai::AI_TYPE_NONE)) n++;
        }
        return n;
    }

    bool duplicatename(clientinfo *ci, char *name)
    {
        if(!name) name = ci->name;
        // Server stability (Nov 28): only connected clients hold a
        // display name; a still-connecting client has none in play yet.
        // clients[] never holds NULL (disconnect removes the entry),
        // so the null check is defensive only.
        loopv(clients) if(clients[i] && clients[i]!=ci && clients[i]->connectionState == CONNECTION_STATE_CONNECTED && !strcmp(name, clients[i]->name)) return true;
        return false;
    }

    const char *colorname(clientinfo *ci, char *name = NULL)
    {
        if(!name) name = ci->name;
        if(name[0] && !duplicatename(ci, name) && ci->state.ai.type == ai::AI_TYPE_NONE) return name;
        static string cname[3];
        static int cidx = 0;
        cidx = (cidx+1)%3;
        formatstring(cname[cidx])(ci->state.ai.type == ai::AI_TYPE_NONE ? "%s \fs\f5(%d)\fS" : "%s \fs\f5[%d]\fS", name, ci->clientnum);
        return cname[cidx];
    }

    void makeInfected(clientinfo *victim, int infectionType = -1, bool forceNetworking = false)
    {
        infectionType++;
        if(!forceNetworking && victim->aireinit == 2) victim->state.infectedType = infectionType;
        else sendf(-1, 1, "ri3", N_INFECT, victim->clientnum, victim->state.infectedType = infectionType);
    }

    void instantRespawn(clientinfo *victim)
    {
        extern void sendspawn(clientinfo *ci);
        victim->position.setsize(0);
        victim->state.state = CS_DEAD;
        victim->state.respawn();
        sendspawn(victim);
    }

    struct servmode
    {
        virtual ~servmode() {}

        virtual void entergame(clientinfo *ci) {}
        virtual void leavegame(clientinfo *ci, bool disconnecting = false) {}

        virtual void moved(clientinfo *ci, const vec &oldpos, bool oldclip, const vec &newpos, bool newclip) {}
        virtual bool canspawn(clientinfo *ci, bool connecting = false) { return true; }
        virtual void spawned(clientinfo *ci) {}
        virtual int fragvalue(clientinfo *victim, clientinfo *actor)
        {
            if(victim==actor || isteam(victim->team, actor->team)) return -1;
            return 1;
        }
        virtual bool died(clientinfo *victim, clientinfo *actor) { return false; }
        virtual bool canchangeteam(clientinfo *ci, const char *oldteam, const char *newteam) { return true; }
        virtual void changeteam(clientinfo *ci, const char *oldteam, const char *newteam) {}
        virtual void initclient(clientinfo *ci, packetbuf &p, bool connecting) {}
        virtual void update() {}
        virtual void updateRaw() {}
        virtual void cleanup() {}
        virtual void newmap() {}
        virtual void setup() {}
        virtual void intermission() {}
        virtual bool hidefrags() { return false; }
        virtual int getteamscore(const char *team) { return 0; }
        virtual void getteamscores(vector<teamscore> &scores) {}
        virtual bool extinfoteam(const char *team, ucharbuf &p) { return false; }
        virtual clientinfo *getcinfo(int n) { return NULL; }

        virtual void onSpawn(clientinfo *victim) {}

        virtual void buildworldstate(struct worldstate &ws) { }
        virtual bool shouldBalanceBots(bool botbalance) { return botbalance; }
    };

    #define SERVMODE 1
    #include "gamemode/capture.h"
    #include "gamemode/ctf.h"
    #include "gamemode/infection.h"
    #include "gamemode/dmsp.h"

    captureservmode capturemode;
    ctfservmode ctfmode;
    infectionservmode infectionmode;
    dmspservmode dmspmode;
    servmode *smode = NULL;

    bool canspawnitem(int type) { return !m_noitems && !m_noammo && type>=I_AMMO && type<=I_QUAD; }

    int spawntime(int type)
    {
        if(m_classicsp) return INT_MAX;
        int np = numclients(-1, true, false);
        np = np<3 ? 4 : (np>4 ? 2 : 3);         // spawn times are dependent on number of players
        int sec = 0;
        switch(type)
        {
            case I_AMMO:
            case I_AMMO2:
            case I_AMMO3:
            case I_AMMO4:
                sec = np*4;
                break;

            case I_HEALTH:
            case I_HEALTH2:
            case I_HEALTH3:
                sec = np*5;
                if(m_infection) sec += rnd(120);
                break;

            case I_GREENARMOUR:
            case I_YELLOWARMOUR:
                sec = 20;
                break;

            case I_MORTAR:
            case I_QUAD:
                sec = 40+rnd(40);
                break;
        }
        return sec*1000;
    }

    bool delayspawn(int type)
    {
        switch(type)
        {
            case I_GREENARMOUR:
            case I_YELLOWARMOUR:
                return !m_classicsp;
                break;

            case I_HEALTH:
            case I_HEALTH2:
            case I_HEALTH3:
                return m_infection;
                break;

            case I_QUAD:
                return true;
                break;

            default:
                return false;
        }
    }

    bool pickup(int i, int sender)         // server side item pickup, acknowledge first client that gets it
    {
        if((m_timed && gamemillis>=gamelimit) || !sents.inrange(i) || !sents[i].spawned) return false;
        clientinfo *ci = getinfo(sender);
        if(!ci || (!ci->local && !ci->state.canpickup(sents[i].type))) return false;
        sents[i].spawned = false;
        sents[i].spawntime = spawntime(sents[i].type);
        sendf(-1, 1, "ri3", N_ITEMACC, i, sender);
        ci->state.pickup(sents[i].type);
        return true;
    }

    clientinfo *choosebestclient(float &bestrank)
    {
        clientinfo *best = NULL;
        bestrank = -1;
        loopv(clients)
        {
            clientinfo *ci = clients[i];
            if(ci->state.timeplayed<0) continue;
            float rank = ci->state.state!=CS_SPECTATOR ? ci->state.effectiveness/max(ci->state.timeplayed, 1) : -1;
            if(!best || rank > bestrank) { best = ci; bestrank = rank; }
        }
        return best;
    }

    void autoteam()
    {
        static const char * const teamnames[2] = {TEAM_0, TEAM_1};
        vector<clientinfo *> team[2];
        float teamrank[2] = {0, 0};
        for(int round = 0, remaining = clients.length(); remaining>=0; round++)
        {
            int first = round&1, second = (round+1)&1, selected = 0;
            while(teamrank[first] <= teamrank[second])
            {
                float rank;
                clientinfo *ci = choosebestclient(rank);
                if(!ci) break;
                if(smode && smode->hidefrags()) rank = 1;
                else if(selected && rank<=0) break;
                ci->state.timeplayed = -1;
                team[first].add(ci);
                if(rank>0) teamrank[first] += rank;
                selected++;
                if(rank<=0) break;
            }
            if(!selected) break;
            remaining -= selected;
        }
        loopi(sizeof(team)/sizeof(team[0]))
        {
            loopvj(team[i])
            {
                clientinfo *ci = team[i][j];
                if(!strcmp(ci->team, teamnames[i])) continue;
                copystring(ci->team, teamnames[i], MAXTEAMLEN+1);
                sendf(-1, 1, "riisi", N_SETTEAM, ci->clientnum, teamnames[i], -1);
            }
        }
    }

    struct teamrank
    {
        const char *name;
        float rank;
        int clients;

        teamrank(const char *name) : name(name), rank(0), clients(0) {}
    };

    const char *chooseworstteam(const char *suggest = NULL, clientinfo *exclude = NULL)
    {
        teamrank teamranks[2] = { teamrank(TEAM_0), teamrank(TEAM_1) };
        const int numteams = sizeof(teamranks)/sizeof(teamranks[0]);
        loopv(clients)
        {
            clientinfo *ci = clients[i];
            if(ci==exclude || ci->state.ai.type != ai::AI_TYPE_NONE || ci->state.state==CS_SPECTATOR || !ci->team[0]) continue;
            ci->state.timeplayed += lastmillis - ci->state.lasttimeplayed;
            ci->state.lasttimeplayed = lastmillis;

            loopj(numteams) if(!strcmp(ci->team, teamranks[j].name))
            {
                teamrank &ts = teamranks[j];
                ts.rank += ci->state.effectiveness/max(ci->state.timeplayed, 1);
                ts.clients++;
                break;
            }
        }
        teamrank *worst = &teamranks[numteams-1];
        loopi(numteams-1)
        {
            teamrank &ts = teamranks[i];
            if(smode && smode->hidefrags())
            {
                if(ts.clients < worst->clients || (ts.clients == worst->clients && ts.rank < worst->rank)) worst = &ts;
            }
            else if(ts.rank < worst->rank || (ts.rank == worst->rank && ts.clients < worst->clients)) worst = &ts;
        }
        return worst->name;
    }

    void writedemo(int chan, void *data, int len)
    {
        if(!demorecord) return;
        int stamp[3] = { gamemillis, chan, len };
        lilswap(stamp, 3);
        demorecord->write(stamp, sizeof(stamp));
        demorecord->write(data, len);
    }

    void recordpacket(int chan, void *data, int len)
    {
        writedemo(chan, data, len);
    }

    void enddemorecord()
    {
        if(!demorecord) return;

        DELETEP(demorecord);

        if(!demotmp) return;

        int len = demotmp->size();
        time_t t = time(NULL);
        char *timestr = ctime(&t), *trim = timestr + strlen(timestr);
        while(trim>timestr && isspace(*--trim)) *trim = '\0';
        defformatstring(demoinfo)("%s: %s, %s, %.2f%s", timestr, modename(gamemode), smapname, len > 1024*1024 ? len/(1024*1024.f) : len/1024.0f, len > 1024*1024 ? "MB" : "kB");
        sendservmsgf(-1, "demo \"%s\" recorded", demoinfo);

        createdir(demodir);
        defformatstring(demoname)("%s/%s-%s.dmo", demodir, timestr, smapname);
        demotmp->seek(0, SEEK_SET);
        uchar buffer[4096];
        int read;
        stream *f = openfile(demoname, "w+b");
        if(f)
        {
            while((read = demotmp->read(buffer, 4096)) > 0)
            {
                f->write(buffer, read);
            }
            delete f;
        }
        else
        {
            conoutf(CON_ERROR, "Could not write demo, could not open demo file: %s", demoname);
        }
        DELETEP(demotmp);
    }

    int welcomepacket(packetbuf &p, clientinfo *ci);
    void sendwelcome(clientinfo *ci);

    void setupdemorecord()
    {
        // Demo recording DISABLED (Ed, Nov 9): we should not be demo
        // recording at all. Guard here so no config value can re-enable it;
        // recordpacket/writedemo/enddemorecord are already no-ops when
        // demorecord is NULL, so the whole demo path stays inert.
        return;
        if(!m_mp(gamemode) || m_edit) return;

        demotmp = opentempfile("demorecord", "w+b");
        if(!demotmp) return;

        stream *f = opengzfile(NULL, "wb", demotmp);
        if(!f) { DELETEP(demotmp); return; }

        sendservmsg("recording demo");

        demorecord = f;

        demoheader hdr;
        memcpy(hdr.magic, DEMO_MAGIC, sizeof(hdr.magic));
        hdr.version = DEMO_VERSION;
        hdr.protocol = PROTOCOL_VERSION;
        lilswap(&hdr.version, 2);
        demorecord->write(&hdr, sizeof(demoheader));

        packetbuf p(MAXTRANS, ENET_PACKET_FLAG_RELIABLE);
        welcomepacket(p, NULL);
        writedemo(1, p.buf, p.len);
    }

    void listdemos(int cn)
    {
        packetbuf p(MAXTRANS, ENET_PACKET_FLAG_RELIABLE);
        putint(p, N_SENDDEMOLIST);
        putint(p, demos.length());
        loopv(demos) sendstring(demos[i].info, p);
        sendpacket(cn, 1, p.finalize());
    }

    void cleardemos(int n)
    {
        if(!n)
        {
            loopv(demos) delete[] demos[i].data;
            demos.shrink(0);
            sendservmsg("cleared all demos");
        }
        else if(demos.inrange(n-1))
        {
            delete[] demos[n-1].data;
            demos.remove(n-1);
            sendservmsgf("cleared demo %d", n);
        }
    }

    static void freegetmap(ENetPacket *packet)
    {
        loopv(clients)
        {
            clientinfo *ci = clients[i];
            if(ci->getmap == packet) ci->getmap = NULL;
        }
    }

    static void freegetdemo(ENetPacket *packet)
    {
        loopv(clients)
        {
            clientinfo *ci = clients[i];
            if(ci->getdemo == packet) ci->getdemo = NULL;
        }
    }

    void senddemo(clientinfo *ci, int num)
    {
        if(ci->getdemo) return;
        if(!num) num = demos.length();
        if(!demos.inrange(num-1)) return;
        demofile &d = demos[num-1];
        if((ci->getdemo = sendf(ci->clientnum, 2, "rim", N_SENDDEMO, d.len, d.data)))
            ci->getdemo->freeCallback = freegetdemo;
    }

    void enddemoplayback()
    {
        if(!demoplayback) return;
        DELETEP(demoplayback);

        loopv(clients) sendf(clients[i]->clientnum, 1, "ri3", N_DEMOPLAYBACK, 0, clients[i]->clientnum);

        sendservmsg("demo playback finished");

        loopv(clients) sendwelcome(clients[i]);
    }

    void setupdemoplayback()
    {
        if(demoplayback) return;
        demoheader hdr;
        string msg;
        msg[0] = '\0';
        defformatstring(file)("%s/%s.dmo", game::demodir, smapname);
        demoplayback = opengzfile(file, "rb");
        if(!demoplayback) formatstring(msg)("could not read demo \"%s\"", file);
        else if(demoplayback->read(&hdr, sizeof(demoheader))!=sizeof(demoheader) || memcmp(hdr.magic, DEMO_MAGIC, sizeof(hdr.magic)))
            formatstring(msg)("\"%s\" is not a demo file", file);
        else
        {
            lilswap(&hdr.version, 2);
            if(hdr.version!=DEMO_VERSION) formatstring(msg)("demo \"%s\" requires an %s version of Revelade Revolution", file, hdr.version<DEMO_VERSION ? "older" : "newer");
            else if(hdr.protocol!=PROTOCOL_VERSION) formatstring(msg)("demo \"%s\" requires an %s version of Revelade Revolution", file, hdr.protocol<PROTOCOL_VERSION ? "older" : "newer");
        }
        if(msg[0])
        {
            DELETEP(demoplayback);
            sendservmsg(msg);
            return;
        }

        sendservmsgf("playing demo \"%s\"", file);

        demomillis = 0;
        sendf(-1, 1, "ri3", N_DEMOPLAYBACK, 1, -1);

        if(demoplayback->read(&nextplayback, sizeof(nextplayback))!=sizeof(nextplayback))
        {
            enddemoplayback();
            return;
        }
        lilswap(&nextplayback, 1);
    }

    void readdemo()
    {
        if(!demoplayback) return;
        demomillis += curtime;
        while(demomillis>=nextplayback)
        {
            int chan, len;
            if(demoplayback->read(&chan, sizeof(chan))!=sizeof(chan) ||
               demoplayback->read(&len, sizeof(len))!=sizeof(len))
            {
                enddemoplayback();
                return;
            }
            lilswap(&chan, 1);
            lilswap(&len, 1);
            ENetPacket *packet = enet_packet_create(NULL, len+1, 0);
            if(!packet || demoplayback->read(packet->data+1, len)!=size_t(len))
            {
                if(packet) enet_packet_destroy(packet);
                enddemoplayback();
                return;
            }
            packet->data[0] = N_DEMOPACKET;
            sendpacket(-1, chan, packet);
            if(!packet->referenceCount) enet_packet_destroy(packet);
            if(!demoplayback) break;
            if(demoplayback->read(&nextplayback, sizeof(nextplayback))!=sizeof(nextplayback))
            {
                enddemoplayback();
                return;
            }
            lilswap(&nextplayback, 1);
        }
    }

    void stopdemo()
    {
        if(m_demo) enddemoplayback();
        else enddemorecord();
    }

    void pausegame(bool val, clientinfo *ci)
    {
        if(gamepaused==val) return;
        gamepaused = val;
        sendf(-1, 1, "riii", N_PAUSEGAME, gamepaused ? 1 : 0, ci ? ci->clientnum : -1);
    }

    void checkpausegame()
    {
        // Battlegrounds (v0.1.40): the 10s start countdown holds the
        // pause even with no privileged players present (dedicated
        // servers); bg_tick releases it on time.
        if(bg_start_active) return;
        if(!gamepaused) return;
        int admins = 0;
        loopv(clients) if(clients[i]->privilege >= (restrictpausegame ? PRIV_ADMIN : PRIV_MASTER) || clients[i]->local) admins++;
        if(!admins) pausegame(false);
    }

    void forcepaused(bool paused)
    {
        pausegame(paused);
    }

    bool ispaused() { return gamepaused; }

    void changegamespeed(int val, clientinfo *ci = NULL)
    {
        val = clamp(val, 10, 1000);
        if(gamespeed==val) return;
        gamespeed = val;
        sendf(-1, 1, "riii", N_GAMESPEED, gamespeed, ci ? ci->clientnum : -1);
    }

    void forcegamespeed(int speed)
    {
        changegamespeed(speed);
    }

    int scaletime(int t) { return t*gamespeed; }

    void hashpassword(int cn, int sessionid, const char *pwd, char *result, int maxlen)
    {
        char buf[2*sizeof(string)];
        formatstring(buf)("%d %d ", cn, sessionid);
        copystring(&buf[strlen(buf)], pwd);
        if(!hashstring(buf, result, maxlen)) *result = '\0';
    }

    bool checkpassword(clientinfo *ci, const char *wanted, const char *given)
    {
        string hash;
        hashpassword(ci->clientnum, ci->sessionid, wanted, hash, sizeof(hash));
        return !strcmp(hash, given);
    }

    //TODO: check if the player deserves PRIV_PLAYER
    void revokemaster(clientinfo *ci)
    {
        ci->privilege = getDowngradedPrivilege(ci->privilege);
        if(ci->state.state==CS_SPECTATOR && !ci->local) aiman::removeai(ci);

        loopv(clients)
        {
            if(clients[i]->privilege >= PRIV_MASTER) return; //There are still masters left
        }

        //Reset
        mastermode = MM_OPEN;
        allowedips.shrink(0);

        loopv(clients)
        {
            if(clients[i]->privilege >= PRIV_ADMIN) return; //There are still admins left
        }

        checkpausegame();
    }

    void sendPrivilegeList()
    {
        packetbuf p(MAXTRANS, ENET_PACKET_FLAG_RELIABLE);

        putint(p, N_CURRENTMASTER);
        putint(p, mastermode);

        loopv(clients)
        {
            putint(p, clients[i]->clientnum);
            putint(p, clients[i]->privilege);
        }

        sendpacket(-1, 1, p.finalize());
    }

    void setmaster(clientinfo *ci, bool val, int target = -1, const char *pass = "")
    {
        clientinfo *targetInfo = NULL;

        if(val)
        {
            if(target >= 0 && target != ci->clientnum)
            {
                if(ci->privilege < PRIV_MASTER) return; //Access denied

                targetInfo = (server::clientinfo *)getclientinfo(target);
                if(!targetInfo) return; //Invalid client
                int newRank = getUpgradedPrivilege(targetInfo->privilege);
                if(newRank <= targetInfo->privilege) return; //Nothing changed
                targetInfo->privilege = newRank;

                sendservmsgf(-1, "%s gave %s %s.", colorname(ci), colorname(targetInfo), getPrivilegeName(targetInfo->privilege));
            }
            else
            {
                targetInfo = ci;

                int newRank = PRIV_NONE;
                #ifdef SERVER
                if(pass && pass[0] && lua::pushEvent("client.setmaster"))
                {
                    lua_pushnumber(lua::L, ci->clientnum);
                    lua_pushstring(lua::L, pass);
                    lua_call(lua::L, 2, 1);
                        newRank = lua_tonumber(lua::L, -1);
                    lua_pop(lua::L, 1);
                }
                else
                {
                #endif
                    if(ci->state.state==CS_SPECTATOR && !ci->local) return; // Spectators cannot claim master

                    loopv(clients) if(ci!=clients[i] && clients[i]->privilege >= PRIV_MASTER && getUpgradedPrivilege(targetInfo->privilege) <= clients[i]->privilege)
                    {
                        return; //Higher ranked are present
                    }

                    if(!(mastermask&MM_AUTOAPPROVE) && getUpgradedPrivilege(targetInfo->privilege) <= PRIV_MASTER && !ci->local)
                    {
                        sendf(ci->clientnum, 1, "ris", N_SERVMSG, "This server does not allow public mastership.");
                        return; // ^
                    }
                    else
                    {
                        #ifdef SERVER
                        if(lua::pushEvent("client.setmaster"))
                        {
                            lua_pushnumber(lua::L, ci->clientnum);
                            lua_pushstring(lua::L, "");
                            lua_call(lua::L, 2, 1);
                                newRank = lua_tonumber(lua::L, -1);
                            lua_pop(lua::L, 1);
                        }
                        #endif
                        
                        if(newRank < PRIV_NONE)
                        {
                            newRank = getUpgradedPrivilege(targetInfo->privilege);
                        }
                    }
                #ifdef SERVER
                }
                #endif
                
                if(newRank <= targetInfo->privilege) return; //Nothing changed
                targetInfo->privilege = newRank;
                
                sendservmsgf(-1, "%s claimed %s.", colorname(targetInfo), getPrivilegeName(targetInfo->privilege));                     
            }
        }
        else
        {
            int oldPriv;
            string msg;
            if(target >= 0 && target != ci->clientnum)
            {
                targetInfo = (server::clientinfo *)getclientinfo(target);
                if(!targetInfo) return; //Invalid client

                if(targetInfo->privilege > ci->privilege) return; //Higher ranked

                formatstring(msg)("%s took away the privilege of %s.", colorname(ci), colorname(targetInfo));
            }
            else
            {
                if(!ci->privilege) return; //Nothing to give away
                targetInfo = ci;

                formatstring(msg)("%s gave up his privilege.", colorname(targetInfo));
            }

            oldPriv = targetInfo->privilege;
            revokemaster(targetInfo);
            if(oldPriv > targetInfo->privilege)
            {
                sendservmsg(msg);
            }
            else
            {
                return; //Nothing changed
            }
        }

        checkpausegame();
        sendPrivilegeList();
    }

    bool trykick(clientinfo *ci, int victim, const char *reason = NULL, const char *authname = NULL, const char *authdesc = NULL, int authpriv = PRIV_NONE, bool trial = false)
    {
        int priv = ci->privilege;
        if(authname)
        {
            if(priv >= authpriv || ci->local) authname = authdesc = NULL;
            else priv = authpriv;
        }
        if((priv >= PRIV_MASTER || ci->local) && ci->clientnum!=victim)
        {
            clientinfo *vinfo = (clientinfo *)getclientinfo(victim);
            if(vinfo && vinfo->connectionState == CONNECTION_STATE_CONNECTED && (priv >= vinfo->privilege || ci->local) && vinfo->privilege < PRIV_ADMIN && !vinfo->local)
            {
                if(trial) return true;
                string kicker;
                if(authname)
                {
                    if(authdesc && authdesc[0]) formatstring(kicker)("%s as '\fs\f5%s\fS' [\fs\f0%s\fS]", colorname(ci), authname, authdesc);
                    else formatstring(kicker)("%s as '\fs\f5%s\fS'", colorname(ci), authname);
                }
                else copystring(kicker, colorname(ci));
                if(reason && reason[0]) sendservmsgf("%s kicked %s because: %s", kicker, colorname(vinfo), reason);
                else sendservmsgf("%s kicked %s", kicker, colorname(vinfo));
                uint ip = getclientip(victim);
                addban(ip, 4*60*60000);
                kickclients(ip, ci, priv);
            }
        }
        return false;
    }
    savedscore *findscore(clientinfo *ci, bool insert)
    {
        uint ip = getclientip(ci->clientnum);
        if(!ip && !ci->local) return 0;
        if(!insert)
        {
            loopv(clients)
            {
                clientinfo *oi = clients[i];
                if(oi->clientnum != ci->clientnum && getclientip(oi->clientnum) == ip && !strcmp(oi->name, ci->name))
                {
                    oi->state.timeplayed += lastmillis - oi->state.lasttimeplayed;
                    oi->state.lasttimeplayed = lastmillis;
                    static savedscore curscore;
                    curscore.save(oi->state);
                    return &curscore;
                }
            }
        }
        loopv(scores)
        {
            savedscore &sc = scores[i];
            if(sc.ip == ip && !strcmp(sc.name, ci->name)) return &sc;
        }
        if(!insert) return 0;
        savedscore &sc = scores.add();
        sc.ip = ip;
        copystring(sc.name, ci->name);
        return &sc;
    }

    void savescore(clientinfo *ci)
    {
        savedscore *sc = findscore(ci, true);
        if(sc) sc->save(ci->state);
    }

    int checktype(int type, clientinfo *ci)
    {
        if(ci && ci->local) return type;
        // only allow edit messages in coop-edit mode
        if(type>=N_EDITENT && type<=N_EDITVAR && !m_edit) return -1;
        // server only messages
        static const int servtypes[] = {
            N_SERVINFO, N_INITCLIENT, N_WELCOME, N_MAPRELOAD, N_SERVMSG, N_DAMAGE, N_HITPUSH, N_SHOTFX,
            N_EXPLODEFX, N_DIED, N_SPAWNSTATE, N_FORCEDEATH, N_ITEMACC, N_ITEMSPAWN, N_TIMEUP, N_CDIS,
            N_PONG, N_RESUME, N_BASESCORE, N_BASEINFO, N_BASEREGEN, N_ANNOUNCE,
            N_SENDDEMOLIST, N_SENDDEMO, N_DEMOPLAYBACK, N_SENDMAP, N_DROPFLAG, N_SCOREFLAG, N_RETURNFLAG,
            N_RESETFLAG, N_INVISFLAG, N_CLIENT, N_AUTH_SERVER_HELLO, N_SERVER_AUTH, N_INITAI, N_SETONFIRE,
            N_SURVINIT, N_SURVREASSIGN, N_SURVSPAWNSTATE, N_SURVNEWROUND, N_GUTS, N_SHOPOPEN };
        if(ci)
        {
            loopi(sizeof(servtypes)/sizeof(int)) if(type == servtypes[i]) return -1;
            if(type < N_EDITENT || type > N_EDITVAR || !m_edit)
            {
                if(type != N_POS && ++ci->overflow >= 250) return -2;
            }
        }
        return type;
    }

    struct worldstate
    {
        int uses, len;
        uchar *data;

        worldstate() : uses(0), len(0), data(NULL) {}

        void setup(int n) { len = n; data = new uchar[n]; }
        void cleanup() { DELETEA(data); len = 0; }
        bool contains(const uchar *p) const { return p >= data && p < &data[len]; }
    };

    vector<worldstate> worldstates;
    bool reliablemessages = false;

    void cleanworldstate(ENetPacket *packet)
    {
        loopv(worldstates)
        {
            worldstate &ws = worldstates[i];
            if(!ws.contains(packet->data)) continue;
            ws.uses--;
            if(ws.uses <= 0)
            {
                ws.cleanup();
                worldstates.removeunordered(i);
            }
            break;
        }
    }

    void flushclientposition(clientinfo &ci)
    {
        if(ci.position.empty() || (!hasnonlocalclients() && !demorecord)) return;
        packetbuf p(ci.position.length(), 0);
        p.put(ci.position.getbuf(), ci.position.length());
        ci.position.setsize(0);
        sendpacket(-1, 0, p.finalize(), ci.ownernum);
    }

    static void sendpositions(worldstate &ws, ucharbuf &wsbuf)
    {
        if(wsbuf.empty()) return;
        int wslen = wsbuf.length();
        recordpacket(0, wsbuf.buf, wslen);
        wsbuf.put(wsbuf.buf, wslen);
        loopv(clients)
        {
            clientinfo &ci = *clients[i];
            if(ci.state.ai.type != ai::AI_TYPE_NONE) continue;
            uchar *data = wsbuf.buf;
            int size = wslen;
            if(ci.wsdata >= wsbuf.buf) { data = ci.wsdata + ci.wslen; size -= ci.wslen; }
            if(size <= 0) continue;
            ENetPacket *packet = enet_packet_create(data, size, ENET_PACKET_FLAG_NO_ALLOCATE);
            sendpacket(ci.clientnum, 0, packet);
            if(packet->referenceCount) { ws.uses++; packet->freeCallback = cleanworldstate; }
            else enet_packet_destroy(packet);
        }
        wsbuf.offset(wsbuf.length());
    }

    static inline void addposition(worldstate &ws, ucharbuf &wsbuf, int mtu, clientinfo &bi, clientinfo &ci)
    {
        if(bi.position.empty()) return;
        if(wsbuf.length() + bi.position.length() > mtu) sendpositions(ws, wsbuf);
        int offset = wsbuf.length();
        wsbuf.put(bi.position.getbuf(), bi.position.length());
        bi.position.setsize(0);
        int len = wsbuf.length() - offset;
        if(ci.wsdata < wsbuf.buf) { ci.wsdata = &wsbuf.buf[offset]; ci.wslen = len; }
        else ci.wslen += len;
    }

    static void sendmessages(worldstate &ws, ucharbuf &wsbuf)
    {
        if(wsbuf.empty()) return;
        int wslen = wsbuf.length();
        recordpacket(1, wsbuf.buf, wslen);
        wsbuf.put(wsbuf.buf, wslen);
        loopv(clients)
        {
            clientinfo &ci = *clients[i];
            if(ci.state.ai.type != ai::AI_TYPE_NONE) continue;
            uchar *data = wsbuf.buf;
            int size = wslen;
            if(ci.wsdata >= wsbuf.buf) { data = ci.wsdata + ci.wslen; size -= ci.wslen; }
            if(size <= 0) continue;
            ENetPacket *packet = enet_packet_create(data, size, (reliablemessages ? ENET_PACKET_FLAG_RELIABLE : 0) | ENET_PACKET_FLAG_NO_ALLOCATE);
            sendpacket(ci.clientnum, 1, packet);
            if(packet->referenceCount) { ws.uses++; packet->freeCallback = cleanworldstate; }
            else enet_packet_destroy(packet);
        }
        wsbuf.offset(wsbuf.length());
    }

    static inline void addmessages(worldstate &ws, ucharbuf &wsbuf, int mtu, clientinfo &bi, clientinfo &ci)
    {
        if(bi.messages.empty()) return;
        if(wsbuf.length() + 10 + bi.messages.length() > mtu) sendmessages(ws, wsbuf);
        int offset = wsbuf.length();
        putint(wsbuf, N_CLIENT);
        putint(wsbuf, bi.clientnum);
        putuint(wsbuf, bi.messages.length());
        wsbuf.put(bi.messages.getbuf(), bi.messages.length());
        bi.messages.setsize(0);
        int len = wsbuf.length() - offset;
        if(ci.wsdata < wsbuf.buf) { ci.wsdata = &wsbuf.buf[offset]; ci.wslen = len; }
        else ci.wslen += len;
    }

    bool buildworldstate()
    {
        int wsmax = 0;
        loopv(clients)
        {
            clientinfo &ci = *clients[i];
            ci.overflow = 0;
            ci.wsdata = NULL;
            wsmax += ci.position.length();
            if(ci.messages.length()) wsmax += 10 + ci.messages.length();
        }
        if(wsmax <= 0)
        {
            reliablemessages = false;
            return false;
        }
        worldstate &ws = worldstates.add();
        ws.setup(2*wsmax);
        int mtu = getservermtu() - 100;
        if(mtu <= 0) mtu = ws.len;
        ucharbuf wsbuf(ws.data, ws.len);

        loopv(clients)
        {
            clientinfo &ci = *clients[i];
            if(ci.state.ai.type != ai::AI_TYPE_NONE) continue;
            addposition(ws, wsbuf, mtu, ci, ci);
            loopvj(ci.bots) addposition(ws, wsbuf, mtu, *ci.bots[j], ci);
        }
        sendpositions(ws, wsbuf);

        loopv(clients)
        {
            clientinfo &ci = *clients[i];
            if(ci.state.ai.type != ai::AI_TYPE_NONE) continue;
            addmessages(ws, wsbuf, mtu, ci, ci);
            loopvj(ci.bots) addmessages(ws, wsbuf, mtu, *ci.bots[j], ci);
        }
        sendmessages(ws, wsbuf);

        reliablemessages = false;
        if(ws.uses) return true;
        ws.cleanup();
        worldstates.drop();
        return false;
    }

    bool sendpackets(bool force)
    {
        if(clients.empty() || (!hasnonlocalclients() && !demorecord)) return false;
        enet_uint32 curtime = enet_time_get()-lastsend;
        if(curtime<33 && !force) return false;
        bool flush = buildworldstate();
        lastsend += curtime - (curtime%33);
        return flush;
    }

    template<class T>
    void sendstate(gamestate &gs, T &p)
    {
        putint(p, gs.lifesequence);
        putint(p, gs.guts);
        putint(p, gs.health);
        putint(p, gs.maxhealth);
        putint(p, gs.armour);
        putint(p, gs.armourtype);
        putint(p, gs.playerclass);
        putint(p, gs.playermodel);
        putint(p, gs.gunselect);
        loopi(NUMWEAPS) putint(p, gs.ammo[i]);
    }

    void spawnstate(clientinfo *ci)
    {
        gamestate &gs = ci->state;
        gs.spawnstate(gamemode);
        gs.lifesequence = (gs.lifesequence + 1)&0x7F;
    }

    // --- RPG: Shattered Shield stats (milestone step 5, additive; see src/rpg/stats.h) ---
    // Engine max health follows the RPG formula on RPG maps only. Fresh spawn: full
    // heal, the engine convention (health == maxhealth after spawnstate). Otherwise
    // clamp down only, never silently heal. Called from BOTH first-spawn paths:
    // sendspawn() (respawns) and the inline spawn inside sendinitclient().
    static void rpg_applyspawnhealth(clientinfo *ci)
    {
        if(!rpg::connected() || !rpg::mapactive(smapname)) return;
        if(ci->clientnum == rpg_testspawn_cn && rpg_testspawn_hp > 0)
        {
            ci->state.maxhealth = ci->state.health = rpg_testspawn_hp;
            rpg_testspawn_cn = -1; rpg_testspawn_hp = 0;
            return;
        }
        // Rotting Champion (quest 3): designed 300 HP (Dec 27 leveling
        // tune, was 400: a level 6 chain character dealt 258 damage in
        // ~8s while taking 167 of 180 HP, losing the straight race).
        // spawnstate() inside
        // sendspawn() resets HP to the zombie type base (180), and the
        // character lookup below fails for a mob name, so the 300 set in
        // rpg_spawnchampion never survived (Nov 29 playtest: the champion
        // actually had 180). Re-apply it here, where the spawn pipeline
        // settles HP; setchampioncn runs before sendspawn so this sees it.
        if(ci->clientnum == rpg::championcn() && ci->botgeneration == rpg::championgen())
        {
            ci->state.maxhealth = ci->state.health = 300;
            return;
        }
        int rpg_lvl = 1, rpg_xp = 0;
        if(!rpg::getstats(ci->name, rpg_lvl, rpg_xp)) return;
        gamestate &gs = ci->state;
        int maxhp = rpg::stat_maxhp(rpg_lvl, rpg::buffbonus(ci->name, rpg::ATTR_VITALITY) + rpg::gearbonus(ci->name, rpg::ATTR_VITALITY)) + rpg::maxhpbonusvalue(ci->name); // Phase 2: Vitality buff
        if(gs.health >= gs.maxhealth) gs.health = maxhp;
        else if(gs.health > maxhp) gs.health = maxhp;
        gs.maxhealth = maxhp;
    }

    void sendspawn(clientinfo *ci)
    {
        gamestate &gs = ci->state;
        spawnstate(ci);
        rpg_applyspawnhealth(ci);
        sendf(ci->ownernum, 1, "ri2i9v", N_SPAWNSTATE, ci->clientnum, gs.lifesequence, gs.guts,
            gs.health, gs.maxhealth,
            gs.armour, gs.armourtype,
            gs.playerclass, gs.playermodel, gs.gunselect, NUMWEAPS, &gs.ammo);
        gs.lastspawn = gamemillis;
    }

    void sendwelcome(clientinfo *ci)
    {
        packetbuf p(MAXTRANS, ENET_PACKET_FLAG_RELIABLE);
        int chan = welcomepacket(p, ci);
        sendpacket(ci->clientnum, chan, p.finalize());
    }

    void putinitclient(clientinfo *ci, packetbuf &p)
    {
        if(ci->state.ai.type != ai::AI_TYPE_NONE)
        {
            putint(p, N_INITAI);
            putint(p, ci->clientnum);
            putint(p, ci->ownernum);
            putint(p, ci->state.ai.type);
            putint(p, ci->state.ai.skill);
            // Order is playermodel then playerclass, matching the
            // client N_INITAI handler and aiman::reinitai. This was
            // swapped, so welcome-snapshot AIs got model/class crossed.
            putint(p, ci->state.playermodel);
            putint(p, ci->state.playerclass);
            sendstring(ci->name, p);
            sendstring(ci->team, p);
        }
        else
        {
            putint(p, N_INITCLIENT);
            putint(p, ci->clientnum);
            sendstring(ci->name, p);
            sendstring(ci->team, p);
            putint(p, ci->state.playerclass);
            putint(p, ci->state.playermodel);
        }
    }

    void welcomeinitclient(packetbuf &p, int exclude = -1)
    {
        loopv(clients)
        {
            clientinfo *ci = clients[i];
            if(ci->connectionState != CONNECTION_STATE_CONNECTED || ci->clientnum == exclude) continue;

            putinitclient(ci, p);
        }
    }

    bool hasmap(clientinfo *ci)
    {
        return (m_edit && (clients.length() > 0 || ci->local)) ||
               (smapname[0] && (!m_timed || gamemillis < gamelimit || (ci->state.state==CS_SPECTATOR && !ci->privilege && !ci->local) || numclients(ci->clientnum, true, true, true)));
    }
    int welcomepacket(packetbuf &p, clientinfo *ci)
    {
        putint(p, N_WELCOME);
        putint(p, allowweaps);
        putint(p, N_MAPCHANGE);
        sendstring(smapname, p);
        putint(p, gamemode);
        putint(p, notgotitems ? 1 : 0);
        if(!ci || (m_timed && smapname[0]))
        {
            putint(p, N_TIMEUP);
            putint(p, gamemillis < gamelimit && !interm ? max((gamelimit - gamemillis)/1000, 1) : 0);
        }
        if(!notgotitems)
        {
            putint(p, N_ITEMLIST);
            loopv(sents) if(sents[i].spawned)
            {
                putint(p, i);
                putint(p, sents[i].type);
            }
            putint(p, -1);
        }
        bool hasmaster = false;
        if(mastermode != MM_OPEN)
        {
            putint(p, N_CURRENTMASTER);
            putint(p, mastermode);

            hasmaster = true;
        }
        loopv(clients) if(clients[i]->privilege >= PRIV_MASTER)
        {
            if(!hasmaster)
            {
                putint(p, N_CURRENTMASTER);
                putint(p, mastermode);
                hasmaster = true;
            }
            putint(p, clients[i]->clientnum);
            putint(p, clients[i]->privilege);
        }

        if(hasmaster) putint(p, -1);
        if(gamepaused)
        {
            putint(p, N_PAUSEGAME);
            putint(p, 1);
            putint(p, -1);
        }
        if(gamespeed != 100)
        {
            putint(p, N_GAMESPEED);
            putint(p, gamespeed);
            putint(p, -1);
        }
        if(ci)
        {
            putint(p, N_SETTEAM);
            putint(p, ci->clientnum);
            sendstring(ci->team, p);
            putint(p, -1);
        }
        if(ci && (m_demo || m_mp(gamemode)) && ci->state.state!=CS_SPECTATOR)
        {
            if(smode && !smode->canspawn(ci, true))
            {
                ci->state.state = CS_DEAD;
                putint(p, N_FORCEDEATH);
                putint(p, ci->clientnum);
                sendf(-1, 1, "ri2x", N_FORCEDEATH, ci->clientnum, ci->clientnum);
            }
            else
            {
                gamestate &gs = ci->state;
                spawnstate(ci);
                rpg_applyspawnhealth(ci); // RPG: formula max HP on first spawn too
                putint(p, N_SPAWNSTATE);
                putint(p, ci->clientnum);
                sendstate(gs, p);
                gs.lastspawn = gamemillis;
            }
        }
        if(ci && ci->state.state==CS_SPECTATOR)
        {
            putint(p, N_SPECTATOR);
            putint(p, ci->clientnum);
            putint(p, 1);
            sendf(-1, 1, "ri3x", N_SPECTATOR, ci->clientnum, 1, ci->clientnum);
        }
        if(!ci || clients.length()>1)
        {
            putint(p, N_RESUME);
            loopv(clients)
            {
                clientinfo *oi = clients[i];
                if(ci && oi->clientnum==ci->clientnum) continue;
                putint(p, oi->clientnum);
                putint(p, oi->state.state);
                putint(p, oi->state.frags);
                putint(p, oi->state.flags);
                putint(p, oi->state.quadmillis);
                sendstate(oi->state, p);
            }
            putint(p, -1);
            welcomeinitclient(p, ci ? ci->clientnum : -1);
            // Pre-existing monsters: N_INFECT only ever fired at
            // spawn/reinit, so a joining/reconnecting client never
            // learned the monster type of mobs already in the world
            // and rendered them as playable characters (Dec 15).
            // Send it in the welcome snapshot, after N_INITAI.
            loopv(clients)
            {
                clientinfo *oi = clients[i];
                if(ci && oi->clientnum == ci->clientnum) continue;
                if(oi->state.isInfected())
                {
                    putint(p, N_INFECT);
                    putint(p, oi->clientnum);
                    putint(p, oi->state.infectedType);
                }
            }
            loopv(clients)
            {
                clientinfo *oi = clients[i];
                if(oi->state.ai.type != ai::AI_TYPE_NONE || (ci && oi->clientnum == ci->clientnum)) continue;
                if(oi->mapvote[0])
                {
                    putint(p, N_MAPVOTE);
                    putint(p, oi->clientnum);
                    sendstring(oi->mapvote, p);
                    putint(p, oi->modevote);
                }
            }
        }
        if(smode) smode->initclient(ci, p, true);
        return 1;
    }

    bool restorescore(clientinfo *ci)
    {
        //if(ci->local) return false;
        savedscore *sc = findscore(ci, false);
        if(sc)
        {
            sc->restore(ci->state);
            return true;
        }
        return false;
    }

    void sendresume(clientinfo *ci)
    {
        gamestate &gs = ci->state;
        sendf(-1, 1, "ri3i9i3vi",
            N_RESUME, ci->clientnum, gs.state,
            gs.frags, gs.flags, gs.quadmillis,
            gs.lifesequence, gs.guts, gs.health,
            gs.maxhealth, gs.armour, gs.armourtype,
            gs.playerclass, gs.playermodel, gs.gunselect,
            NUMWEAPS, &gs.ammo, -1);
    }

    void sendinitclient(clientinfo *ci)
    {
        packetbuf p(MAXTRANS, ENET_PACKET_FLAG_RELIABLE);
        putinitclient(ci, p);
        if(ci->state.isInfected())
        {
            putint(p, N_INFECT);
            putint(p, ci->clientnum);
            putint(p, ci->state.infectedType);
        }
        sendpacket(-1, 1, p.finalize(), ci->clientnum);
    }

    void loaditems()
    {
        resetitems();
        notgotitems = true;
        if(m_edit || !loadents(smapname, ments, &mcrc))
        {
            sendservmsg("Requesting entities from clients.");
#ifdef STANDALONE
            freeworldoctree(); // Octree load (Dec 3): no entities means no map - drop the previous map's tree so raycubelos never tests LOS against stale geometry. Dedicated server only: worldio_server.cpp is STANDALONE-only, and the client build has no octree loader (its world octree comes from the client's own map load).
#endif
            return;
        }
        else
        {
            sendservmsgf("Loaded %i entities from map file.", ments.length());
        }
#ifdef STANDALONE
        loadworldoctree(smapname); // Octree load (Dec 3): (re)load the octree for server-side spell LOS; frees the old tree first. Dedicated server only (see above).
#endif
        rpg_env_loadmapwater(); // breath/fall (Dec 26): terrain water plane from the map cfg (server has no terrain layer)
        loopv(ments) if(canspawnitem(ments[i].type))
        {
            server_entity se = { NOTUSED, 0, false };
            while(sents.length()<=i) sents.add(se);
            sents[i].type = ments[i].type;
            if(m_mp(gamemode) && delayspawn(sents[i].type)) sents[i].spawntime = spawntime(sents[i].type);
            else sents[i].spawned = true;
        }
        notgotitems = false;
    }
    // Load check (Dec 23, 2026): silent to players, loud in server log.
    // A permissions slip on the VPS (items.cfg unreadable, packages not
    // traversable) silently disabled quest dialogue and all targeted
    // casting while vendors/Nova kept working. After every RPG map load,
    // verify the three loads that failure mode hid and banner any miss
    // as CON_ERROR so it stands out in the journal. No player notice.
    void rpg_loadcheck()
    {
        if(!rpg::mapactive(smapname)) return;
        int fails = 0;
        if(!rpg::contentfromdata()) { conoutf(CON_ERROR, "rpg: LOAD CHECK FAILED [%s]: items content not from data/rpg/items.cfg (missing/unreadable/rejected - check permissions for the server user)", smapname); fails++; }
        if(rpg::questdefcount() <= 0) { conoutf(CON_ERROR, "rpg: LOAD CHECK FAILED [%s]: no quest definitions loaded - quest dialogue disabled (see quests log above)", smapname); fails++; }
#ifdef STANDALONE
        if(!::haveworldoctree()) { conoutf(CON_ERROR, "rpg: LOAD CHECK FAILED [%s]: map octree not loaded - spell line-of-sight fails closed, targeted/ground casts will refuse (check packages/ permissions)", smapname); fails++; }
#endif
        if(fails) conoutf(CON_ERROR, "rpg: LOAD CHECK FAILED [%s]: %d check(s) failed - see errors above; players are NOT notified", smapname, fails);
        else conoutf("rpg: load check ok [%s]: items from data, %d quests, octree loaded", smapname, rpg::questdefcount());
    }
    void changemap(const char *s, int mode)
    {
        // Battlegrounds (v0.1.40): leaving a battleground (any map/mode
        // other than a battleground mode on a battleground map) ends
        // match state. The match changemap itself (mode 7/17/18 on its
        // map) keeps it; the return changemap (rpg_01, 16) clears it
        // (already cleared by the intermission hook; idempotent here).
        // Point state clears with the match so a later manual load of
        // the map never shows stale owners/scores.
        if(!(bg_isbgmode(mode) && rpg::mapactive(s)))
        {
            bg_match_active = false;
            bg_points_reset(0, s);
            bg_deletebots(); // bots never follow players back to the RPG world
            // Server stability (Nov 28): pending Embers must not survive
            // a match that ends outside the intermission bank path
            // (manual map change mid-match, or the bg_leave last-human
            // return). Otherwise the stale tallies bank into the next
            // match's scoreboard. Banking itself is untouched: the
            // intermission path banks first, so this clear is a no-op
            // there, and disconnected players' entries are forfeited
            // either way (banking applies only to connected players).
            bg_pending.clear();
            bg_match_embers.clear();
            // Step E: a map change away from a battleground drops any
            // unreported match result (same forfeiture as pending
            // Embers above). The normal path reports first (Lua polls
            // during the scoreboard); this only covers a manual move.
            bg_match_results.shrink(0);
            bg_match_winner = 0;
            bg_match_score1 = 0;
            bg_match_score2 = 0;
            bg_match_ended_at = 0;
            bg_match_results_ready = false;
        }
        // --- RPG: Shattered Shield persistence (milestone steps 1+2, additive; see src/rpg) ---
        // Server stability (Nov 28): leaving a battleground for the RPG
        // world must not persist positions under the battleground map
        // name — the map/pos columns are the character's RPG-world
        // position, and the client respawns at Abbott on return. The
        // pre-match RPG position (saved on the way in) stays intact.
        // This covers both the bg_leave last-human path and the normal
        // intermission match-end path, which both funnel through here.
        bool bg_return = bg_isbgmode(gamemode) && rpg::mapactive(smapname) && !(bg_isbgmode(mode) && rpg::mapactive(s));
        loopv(clients)
        {
            clientinfo *ci = clients[i];
            // Battleground instances (Step D): an instance never writes
            // world position data. Its match-start changemap stays on the
            // BG map, so bg_return is false there and this save would
            // otherwise persist BG positions as the character's world spot.
            if(!bg_return && !bg_isinstance() && ci->connectionState == CONNECTION_STATE_CONNECTED && ci->state.ai.type == ai::AI_TYPE_NONE)
                rpg::savepos(ci->name, smapname, ci->state.o.x, ci->state.o.y, ci->state.o.z, 0.0f /* yaw: not on gamestate; reserved for later */);
        }
        stopdemo();
        sendservmsg("Waiting for map to load on all clients");
        pausegame(true);
        changegamespeed(100);
        waitingForMapLoad = true;
        if(smode) smode->cleanup();
        aiman::resetai();
        rpg_clearambients(); // ambient tracking must not survive the AI wipe (see rpg_clearambients)
        rpg_purgeaoes(); // Magi AoE (Nov 29): zones / delayed bursts must not survive a map change
        // Battlegrounds (v0.1.40, Slice 3): resetai() deletes and
        // re-adds bots, so their clientnums change (names are preserved
        // by resetai). Re-point bg_bots at the re-added bots so the
        // return changemap deletes the right ones; without this the
        // stale list misses the match bots entirely.
        if(bg_isbgmode(mode) && rpg::mapactive(s))
        {
            bg_bots.setsize(0);
            loopv(clients) if(clients[i]->state.ai.type == ai::AI_TYPE_BOT) bg_bots.add(clients[i]->clientnum);
        }

        gamemode = mode;
        gamemillis = 0;
        gamelimit = (m_overtime ? 15 : 10)*60000;
        interm = 0;
        nextexceeded = 0;
        copystring(smapname, s);
        // --- RPG: editor Phase 1 (Oct 24, 2026) ---
        // Load per-map NPCs so server talk range checks use the same
        // coordinates as the client's data file. Falls back to the
        // hardcoded table when npcs_<map>.cfg is missing.
        if(s && s[0]) { rpg::loadnpcs(s); rpg_patrolreset(); }
        // --- RPG: quest load fix (Oct 26, 2026) ---
        // Load quests AFTER NPCs, so ss_quest_giver ids resolve against the
        // full NPC table. loadquests() is a no-op once loaded and retries
        // on later map changes until it succeeds, so a broken quest file
        // still logs its failure instead of silently disabling quests.
        // Only on a real map load: an empty map has no NPC table to resolve
        // against, and quests are not needed there.
        if(s && s[0]) rpg::loadquests();
        // --- RPG: spawn table load (Nov 28, Claude plan item 5) ---
        // Spawn points are content now (data/rpg/spawns_<map>.cfg), loaded
        // after quests on every map change, same hook as loadnpcs/loadquests.
        // Falls back to the hardcoded table when the file is missing.
        if(s && s[0]) rpg::loadspawns(s);
        // --- RPG: gathering nodes (Dec 29, mining) ---
        // Load gather_<map>.cfg + pick the rotating active subset, same
        // hook as loadnpcs/loadspawns. Also drops channels/sync tokens.
        if(s && s[0]) rpg_gather_mapchange(s);
        // --- RPG: quest cache reload (quest-save load-drop fix) ---
        // ENTER WORLD connects before the first map change, so the
        // connect-time questcacheload ran with zero quest definitions and
        // the validquest filter dropped every stored row. Definitions load
        // just above, so reload the caches for already-connected clients
        // now that defs exist, and push the restored state to each client.
        // Safe on later map changes: quest/repeatable writes are
        // write-through, so a reload just re-reads current rows.
        // Gate is the map load itself (s && s[0]), NOT the numeric mode:
        // quest definitions load on every non-empty map change, and the
        // RPG maps can load in a non-RPG numeric mode (headless: plain
        // `map rpg_01` runs in mode 1, not 16), while quest UI gates on
        // the map name, not the mode — so a mode gate would silently
        // skip the reload exactly when quests are visible. The reload
        // is read-only and clients ignore quest state on non-RPG maps.
        if(s && s[0])
        {
            loopv(clients)
            {
                clientinfo *ci = clients[i];
                if(ci->connectionState == CONNECTION_STATE_CONNECTED && ci->state.ai.type == ai::AI_TYPE_NONE)
                {
                    rpg::reloadquestcaches(ci->name);
                    rpg_syncquest(ci);
                    rpg_syncbuffs(ci); // bundle: fresh buff list on every map load (covers reconnect)
                    rpg_gather_syncworld(ci); // mining: node states + skills on world entry
                }
            }
        }
        // --- RPG: Shattered Shield stats (milestone step 5, additive) ---
        // A listen-server `map` command changes smapname after clients connected,
        // so the connect-time spawn ran before the map was an RPG map; apply the
        // formula max HP now. Position updates (sendstate) sync it to clients.
        loopv(clients)
        {
            clientinfo *mci = clients[i];
            if(mci->connectionState == CONNECTION_STATE_CONNECTED && mci->state.ai.type == ai::AI_TYPE_NONE)
            {
                rpg_applyspawnhealth(mci);
                sendf(mci->clientnum, 1, "ri2", N_RPG_HPMAX, mci->state.maxhealth);
            }
        }
        loaditems();
        rpg_loadcheck();
        scores.shrink(0);
        shouldcheckteamkills = false;
        teamkills.shrink(0);
        loopv(clients)
        {
            clientinfo *ci = clients[i];
            ci->state.timeplayed += lastmillis - ci->state.lasttimeplayed;
        }

        if(!m_mp(gamemode)) kicknonlocalclients(DISC_LOCAL);

        sendf(-1, 1, "risii", N_MAPCHANGE, smapname, gamemode, 1);

        if(m_teammode && !persistteams) autoteam();
        else if (m_oneteam) loopv(clients) strcpy(clients[i]->team, TEAM_0);

        if(m_capture) smode = &capturemode;
        else if(m_ctf) smode = &ctfmode;
        else if(m_infection) smode = &infectionmode;
        else if(m_dmsp) smode = &dmspmode;
        else smode = NULL;

        if(m_timed && smapname[0]) sendf(-1, 1, "ri2", N_TIMEUP, gamemillis < gamelimit && !interm ? max((gamelimit - gamemillis)/1000, 1) : 0);
        loopv(clients)
        {
            clientinfo *ci = clients[i];
            ci->mapchange();
            ci->state.lasttimeplayed = lastmillis;
        }

        aiman::changemap();

        if(m_demo)
        {
            if(clients.length()) setupdemoplayback();
        }
        else if(demonextmatch)
        {
            demonextmatch = false;
            setupdemorecord();
        }

        if (localrecorddemo == 2) demonextmatch = true;
        else localrecorddemo = 0;

        if(smode) smode->setup();
    }

    void rotatemap(bool next)
    {
        if(!maprotations.inrange(curmaprotation))
        {
            changemap(smapname[0] ? smapname : DEFAULT_MAP, gamemode);
            return;
        }
        if(next) 
        {
            curmaprotation = findmaprotation(gamemode, smapname);
            if(curmaprotation >= 0) nextmaprotation();
            else curmaprotation = smapname[0] ? max(findmaprotation(gamemode, ""), 0) : 0;
        }
        maprotation &rot = maprotations[curmaprotation];
        changemap(rot.map, rot.findmode(gamemode));
    }

    struct votecount
    {
        char *map;
        int mode, count;
        votecount() {}
        votecount(char *s, int n) : map(s), mode(n), count(0) {}
    };

    void checkvotes(bool force = false)
    {
        vector<votecount> votes;
        int maxvotes = 0;
        loopv(clients)
        {
            clientinfo *oi = clients[i];
            if(oi->state.state==CS_SPECTATOR && !oi->privilege && !oi->local) continue;
            if(oi->state.ai.type != ai::AI_TYPE_NONE) continue;
            maxvotes++;
            if(!m_valid(oi->modevote)) continue;
            votecount *vc = NULL;
            loopvj(votes) if(!strcmp(oi->mapvote, votes[j].map) && oi->modevote==votes[j].mode)
            {
                vc = &votes[j];
                break;
            }
            if(!vc) vc = &votes.add(votecount(oi->mapvote, oi->modevote));
            vc->count++;
        }
        votecount *best = NULL;
        loopv(votes) if(!best || votes[i].count > best->count || (votes[i].count == best->count && rnd(2))) best = &votes[i];
        if(force || (best && best->count > maxvotes/2))
        {
            if(demorecord) enddemorecord();
            if(best && (best->count > (force ? 1 : maxvotes/2)))
            {
                sendservmsg(force ? "vote passed by default" : "vote passed by majority");
                changemap(best->map, best->mode);
            }
            else rotatemap(true);
        }
    }

    void forcemap(const char *map, int mode)
    {
        stopdemo();
        if(!map[0] && !m_check(mode, M_EDIT)) 
        {
            int idx = findmaprotation(mode, smapname);
            if(idx < 0 && smapname[0]) idx = findmaprotation(mode, "");
            if(idx < 0) return;
            map = maprotations[idx].map;
        }
        if(hasnonlocalclients()) sendservmsgf("local player forced %s on map %s", modename(mode), map[0] ? map : "[new map]");
        changemap(map, mode);
    }

    void vote(const char *map, int reqmode, int sender)
    {
        clientinfo *ci = getinfo(sender);
        if(!ci || (ci->state.state==CS_SPECTATOR && !ci->privilege && !ci->local) || (!ci->local && !m_mp(reqmode))) return;
        if(!m_valid(reqmode)) return;
        if(!map[0] && !m_check(reqmode, M_EDIT)) 
        {
            int idx = findmaprotation(reqmode, smapname);
            if(idx < 0 && smapname[0]) idx = findmaprotation(reqmode, "");
            if(idx < 0) return;
            map = maprotations[idx].map;
        }
        if(lockmaprotation && !ci->local && ci->privilege < (lockmaprotation > 1 ? PRIV_ADMIN : PRIV_MASTER) && findmaprotation(reqmode, map) < 0) 
        {
            sendf(sender, 1, "ris", N_SERVMSG, "This server has locked the map rotation.");
            return;
        }
        copystring(ci->mapvote, map);
        ci->modevote = reqmode;
        if(ci->local || (ci->privilege && mastermode>=MM_VETO))
        {
            if(demorecord) enddemorecord();
            if(!ci->local || hasnonlocalclients())
                sendservmsgf("%s forced %s on map %s", colorname(ci), modename(ci->modevote), ci->mapvote[0] ? ci->mapvote : "[new map]");
            changemap(ci->mapvote, ci->modevote);
        }
        else
        {
            sendservmsgf("%s suggests %s on map %s (select map to vote)", colorname(ci), modename(reqmode), map[0] ? map : "[new map]");
            checkvotes();
        }
    }

    // --- Battlegrounds: Embers win reward (Nov 1, locked rates) ---
    // +100 Embers to EACH HUMAN player on the winning team, once per
    // game. Called from checkintermission below, which is the single
    // funnel for BOTH win paths: a 3-capture win reaches it via
    // ctfmode::scoreflag -> startintermission -> checkintermission(true),
    // and a timer-end win reaches it directly (fromwin=false). The
    // enclosing `!interm` guard makes it once-per-game: the first call
    // sets interm, so later captures/ticks cannot re-enter. Winner is
    // the totalscore comparison (team 1 = Wolf, team 2 = Raven); a draw
    // grants nothing. Human-only: bots are filtered by AI_TYPE_NONE
    // (they bank nothing, no persistent character). Team match uses
    // ctfteamflag, the same mapping scoreflag uses to credit captures,
    // so a player is paid exactly when their captures counted for the
    // Per-match pending Embers (BG cluster, Nov 3): kill earnings no
    // longer bank immediately. They accrue here and bank only at the
    // scoreboard (bg_pending_bank, called at match end before
    // bg_grantwin); leaving or disconnecting forfeits them, because
    // banking applies only to connected players at that point.
    // bg_pending is declared with the battleground state above (changemap clears it).
    // Step E (Dec 8): record one player's match Embers into the
    // pending master result (instance) instead of banking locally.
    // Accumulates across kill earnings (bg_pending_bank) and the win
    // bonus (bg_grantwin); the team/won flags come from the latest call.
    // BG scoreboard (protocol 288): broadcast every player's real
    // match line. Objectives: CTF flag captures (state.flags) or
    // KOTH/TFF point captures credited at completion. Embers are
    // this match's earned total, never the banked balance.
    static void bg_stats_sync(bool force)
    {
        if(!(m_ctf || m_koth || m_tff)) return;
        if(!force && totalmillis - bg_stats_lastsync < 1000) return;
        bg_stats_lastsync = totalmillis;
        loopv(clients)
        {
            clientinfo *ci = clients[i];
            if(!ci || !ci->name[0] || ci->state.state == CS_SPECTATOR) continue;
            if(ci->state.ai.type != ai::AI_TYPE_NONE && ci->state.ai.type != ai::AI_TYPE_BOT) continue;
            int objectives = m_ctf ? ci->state.flags : ci->state.objectives;
            int embers = 0;
            std::map<std::string, int>::iterator it = bg_match_embers.find(ci->name);
            if(it != bg_match_embers.end()) embers = it->second;
            // ri8, not ri7 (Ed Dec 29: won KOTH, objectives 3, Ember
            // line +0): the digit is the TOTAL int count including the
            // message token (msgsizes N_BG_STATS = 8), so ri7 silently
            // dropped the last vararg -- the Embers -- and the client
            // read 0 at packet end. Every earlier field landed, which
            // is why kills/objectives looked right.
            sendf(-1, 1, "ri8", N_BG_STATS, ci->clientnum, ci->state.frags, ci->state.deaths,
                  ci->state.assists, ci->state.damage, objectives, embers);
        }
    }

    static void bg_result_add(const char *name, int team, int embers, bool won)
    {
        loopv(bg_match_results)
        {
            if(!strcmp(bg_match_results[i].name, name))
            {
                bg_match_results[i].embers += embers;
                bg_match_results[i].team = team;
                if(won) bg_match_results[i].won = true;
                return;
            }
        }
        bg_result_player rp;
        copystring(rp.name, name); rp.team = team; rp.embers = embers; rp.won = won;
        bg_match_results.add(rp);
    }

    static void bg_pending_bank()
    {
        loopv(clients)
        {
            clientinfo *ci = clients[i];
            if(!ci || ci->state.ai.type != ai::AI_TYPE_NONE || !ci->name[0]) continue;
            std::map<std::string, int>::iterator it = bg_pending.find(ci->name);
            if(it == bg_pending.end() || it->second <= 0) continue;
            if(bg_isinstance())
            {
                // Step E: do NOT bank into this instance's rpg.db (a
                // stale copy). Record the kill earnings for the master
                // result; the world banks them into its own rpg.db.
                bg_result_add(ci->name, ctfteamflag(ci->team), it->second, false);
                conoutf("rpg: battleground pending record: +%d Embers to '%s' (for master result)", it->second, ci->name);
                continue;
            }
            int newtotal = rpg::addembers(ci->name, it->second);
            if(newtotal >= 0)
            {
                sendf(ci->clientnum, 1, "ri2", N_RPG_EMBERS, newtotal);
                defformatstring(bankmsg)("+%d Embers banked.", it->second);
                rpg_qmsg(ci, bankmsg);
                conoutf("rpg: battleground pending bank: +%d Embers to '%s' (total %d)", it->second, ci->name, newtotal);
                { defformatstring(ad)("embers=%d total=%d", it->second, newtotal); rpg::gm_audit("bg_embers_banked", ci->name, ad); }
            }
            else conoutf("rpg: WARNING battleground pending bank FAILED for '%s' (+%d Embers) - addembers returned %d (character row missing?)", ci->name, it->second, newtotal);
        }
        bg_pending.clear();
    }

    // winning side; un-teamed/spectator clients map to 0 and never
    // match. Losers get nothing here and nothing is taken back: kill
    // earnings already granted stay (no clawback). Each winner gets a
    // private System-tab line via rpg_qmsg plus an N_RPG_EMBERS sync.
    static void bg_grantwin(int winnerteam)
    {
        if(winnerteam < 1 || winnerteam > 2) return; // draw or invalid: no grant
        // Call to Arms win recording (Nov 1): rides the same once-per-game
        // funnel as the Embers win grant (checkintermission's !interm guard),
        // so a win can never double-record. Mode key maps the battleground
        // gamemode (7/17/18) to its quest key; a win with an unknown mode
        // records no quest progress (never a wrong mode).
        const char *mode = gamemode == BG_MODE_CTF ? "ctf"
                         : gamemode == BG_MODE_KOTH ? "koth"
                         : gamemode == BG_MODE_TFF ? "tff" : NULL;
        loopv(clients)
        {
            clientinfo *ci = clients[i];
            if(!ci || ci->state.ai.type != ai::AI_TYPE_NONE) continue; // bots bank nothing
            if(ctfteamflag(ci->team) != winnerteam) continue; // winning team only
            if(!ci->name[0]) continue;
            bg_match_embers[ci->name] += 100;
            if(bg_isinstance())
            {
                // Step E: do NOT bank into this instance's rpg.db (a
                // stale copy) and do NOT record the Call to Arms win
                // here (it writes quest progress to the local DB, which
                // is lost). Record the +100 win bonus for the master
                // result; the world banks it and applies the win.
                bg_result_add(ci->name, winnerteam, 100, true);
                conoutf("rpg: battleground win record: +100 Embers to '%s' (team %d, for master result)", ci->name, winnerteam);
                { defformatstring(ad)("embers=100 team=%d", winnerteam); rpg::gm_audit("bg_win_recorded", ci->name, ad); }
                continue;
            }
            int newtotal = rpg::addembers(ci->name, 100);
            if(newtotal >= 0)
            {
                sendf(ci->clientnum, 1, "ri2", N_RPG_EMBERS, newtotal);
                rpg_qmsg(ci, "+100 Embers (battleground victory bonus).");
                conoutf("rpg: battleground win: +100 Embers to '%s' (total %d, team %d)", ci->name, newtotal, winnerteam);
                { defformatstring(ad)("embers=100 total=%d team=%d", newtotal, winnerteam); rpg::gm_audit("bg_win_granted", ci->name, ad); }
            }
            else conoutf("rpg: WARNING battleground win grant FAILED for '%s' (+100 Embers, team %d) - addembers returned %d (character row missing?)", ci->name, winnerteam, newtotal);
            // Call to Arms: quest wins record ONLY for humans on the winning
            // team (same loop, same filters as the Embers grant). Wins with
            // no active BGWIN/BGWINALL quest record nothing — progress
            // counts while the quest is active, like kill quests.
            if(rpg::connected() && mode)
            {
                std::vector<int> counted(rpg::questdefcount());
                int ncounted = counted.empty() ? 0 : rpg::questonbgwin(ci->name, mode, &counted[0], (int)counted.size());
                if(ncounted > 0)
                {
                    loopi(ncounted)
                    {
                        const rpg::questdef *qqd = rpg::questdefbyid(counted[i]);
                        if(!qqd) continue;
                        int have = 0, need = 0;
                        rpg::questprogress(ci->name, counted[i], have, need);
                        if(have >= need && need > 0) rpg_qmsg(ci, "Objective complete - return to the Call to Arms board.");
                        else
                        {
                            const rpg::queststage *qs = rpg::queststageof(qqd, rpg::queststate(ci->name, counted[i]));
                            bool bgall = false;
                            if(qs) loopj((int)qs->objectives.size()) if(qs->objectives[j].objtype == rpg::QOBJ_BGWINALL) bgall = true;
                            if(bgall)
                            {
                                defformatstring(qprog)("%s: %d/%d modes won.", qqd->name, have, need);
                                rpg_qmsg(ci, qprog);
                            }
                            else
                            {
                                defformatstring(qprog)("%s: %d/%d battleground wins.", qqd->name, have, need);
                                rpg_qmsg(ci, qprog);
                            }
                        }
                    }
                    rpg_syncquest(ci);
                }
            }
        }
    }

    void checkintermission(bool fromwin = false)
    {
        if(gamemillis >= gamelimit && !interm)
        {
            sendf(-1, 1, "ri2", N_TIMEUP, 0);
            rpg_purgeaoes(); // Magi AoE (Nov 29): zones end at intermission
            if(smode) smode->intermission();
            changegamespeed(100);
            interm = gamemillis + 40000;
            // Battlegrounds (v0.1.40): 30s scoreboard, not 40s. The
            // timer-end winner announces here; objective wins announce
            // at the win itself (ctfmode::scoreflag for CTF, bg_win for
            // KOTH/TFF), so fromwin skips the second announcement. The
            // win grant runs on BOTH paths (it is not conditioned on
            // fromwin): for an objective win the score comparison
            // already names the winning team, since it just hit the
            // target; for a timer-end win it names the higher score.
            // All modes announce Wolf/Raven wins (Ed, Nov 6).
            if((m_ctf || m_koth || m_tff) && rpg::mapactive(smapname))
            {
                interm = gamemillis + 30000;
                int s1 = 0, s2 = 0, winner = 0;
                if(m_ctf) { s1 = ctfmode.totalscore(1); s2 = ctfmode.totalscore(2); }
                else { s1 = bg_point_team_score(gamemode, 1); s2 = bg_point_team_score(gamemode, 2); }
                // CTF objective wins never set bg_winner (only bg_win
                // does, KOTH/TFF), so for CTF the winner comes from
                // the score comparison on BOTH paths: the team that
                // just hit 3 captures has the higher score. (Nov 6:
                // the KOTH/TFF rewrite read bg_winner unconditionally
                // here and silently dropped the +100 Embers grant on
                // CTF 3-capture wins.)
                if(fromwin && (m_koth || m_tff)) winner = bg_winner;
                else winner = s1 > s2 ? 1 : (s2 > s1 ? 2 : 0);
                if(!fromwin)
                {
                    // Timer-end winner (Ed, Nov 6): highest score wins
                    // in EVERY battleground — captures for CTF, hold
                    // seconds for KOTH, points for TFF.
                    if(winner == 1) sendservmsgf("%s team wins the battleground!", bg_teamname(1));
                    else if(winner == 2) sendservmsgf("%s team wins the battleground!", bg_teamname(2));
                    else sendservmsg("The battleground ends in a draw!");
                }
                // No rpg::connected() gate here (Dec 29): on a BG
                // instance the grant only RECORDS the result for the
                // master to bank, and the scoreboard total must show
                // even if this instance's local DB failed to open.
                // Gating on connected() skipped the +100 entirely in
                // that case -- no record, no bank, +0 line. The
                // non-instance bank path still fails safe inside
                // addembers (returns -1, logged) when the DB is down.
                bg_pending_bank();
                bg_grantwin(winner);
                bg_stats_sync(true); // final real lines incl. win Embers for the scoreboard
                if(bg_isinstance())
                {
                    // Step E: the match result is ready for the master.
                    // Winner/scores are set here (single funnel); the
                    // per-player Embers were recorded by bg_pending_bank
                    // / bg_grantwin above. The instance Lua reports it
                    // and the world banks the Embers.
                    bg_match_winner = winner;
                    bg_match_score1 = s1;
                    bg_match_score2 = s2;
                    bg_match_ended_at = int(time(NULL));
                    bg_match_results_ready = true;
                    conoutf("[bgresults] match result ready: winner %d, %d-%d, %d players", winner, s1, s2, bg_match_results.length());
                }
            }

            if(intermissionstats)
            {
                #define MAX_VAR(x) \
                    string max##x##Msg = {0}; int max##x = 0; clientinfo *max##x##Client = NULL; \
                    loopv(clients) \
                    { \
                        if(clients[i]->state. x == max##x) \
                        { \
                            max##x##Client = NULL; \
                            break; \
                        } \
                        else if(clients[i]->state. x > max##x) \
                        { \
                            max##x = clients[i]->state. x; \
                            max##x##Client = clients[i]; \
                    } \
                } \
                if(max##x##Client) formatstring(max##x##Msg)("Max " #x ": %s (%i), ", colorname(max##x##Client), max##x);

                MAX_VAR(frags)
                MAX_VAR(flags)
                MAX_VAR(deaths)
                MAX_VAR(shotdamage)
                MAX_VAR(damage)

                sendservmsgf(-1, "\f2%s%s%s%s%s", maxfragsMsg, m_ctf ? maxflagsMsg : "", maxdeathsMsg, maxshotdamageMsg, maxdamageMsg);
                #undef MAX_VAR
            }
        }
    }

    void startintermission() { gamelimit = min(gamelimit, gamemillis); checkintermission(true); }

    static void rpg_behaviordamage(clientinfo *monster, clientinfo *player); // RPG mob behaviour (Oct 20), defined with the ambient spawner below
    static bool rpg_mobevading(clientinfo *monster); // Phase 1 evade immunity, defined with the ambient spawner below

    // --- RPG: WoW-style attack table (v0.1.146) ---
    // One place gathers attacker/defender combat stats and rolls the table
    // in stats.cpp. Attacker: level + crit chance/mult. Defender: level +
    // Dexterity (dodge) + Strength (parry, Warrior/monster only) + shield
    // (block). Monsters use their level for Dex/Str, a flat 5% crit for
    // 1.5x, and no shield. Players and BG bots resolve by name through
    // getstats; an unknown name (e.g. a bot with no character row) fails
    // closed to the fallback level with no gear/buff bonuses. All rolls
    // are server-side (rand, same pattern as stat_rollcrit); the pure
    // table math lives in stats.cpp so a harness can test it.
    // PvP gear note: the table itself does not distinguish PvP from PvE
    // (same dodge/parry/block chances). The "better reduction against
    // other players" is the EXISTING pvpreduce layer (stat_mitigatepvp in
    // dodamage below): armor mitigation first, then the target's summed
    // PvP % off the mitigated value, and only when the attacker is a
    // player — monster damage never reaches it. The table-adjusted damage
    // flows into that layer unchanged, so a blocked/crit/glancing hit
    // against a player is reduced again by their PvP gear.
    struct rpg_atkfighter
    {
        int level;        // combat level
        int dex;          // defender: effective Dexterity (dodge)
        int str;          // defender: effective Strength (parry)
        bool canparry;    // defender: Warrior players and monsters
        bool hasshield;   // defender: Duskthorn Aegis in the off hand
        float critchance; // attacker: % (players: stat_critchance; monsters: flat 5)
        float critmult;   // attacker: x (players: stat_critmult; monsters: flat 1.5)
    };
    static bool rpg_atk_hasshield(const char *name)
    {
        // The Duskthorn Aegis is the only shield in the data (the Magi
        // book shares the off-hand slot but is not a shield). When more
        // shields are added this wants a proper "shield" item flag;
        // until then the id check is the exact gate.
        if(!name || !name[0]) return false;
        int id = rpg::equippeditem(name, rpg::SLOT_OFFHAND);
        if(id < 0) return false;
        return id == rpg::finditem("pvp_warrior_shield");
    }
    static void rpg_atk_attacker(clientinfo *ci, int fallbacklevel, rpg_atkfighter &f)
    {
        f.level = fallbacklevel; f.dex = 0; f.str = 0; f.canparry = false; f.hasshield = false;
        f.critchance = 5.0f; f.critmult = 1.5f; // monster default; players override below
        if(!ci) return;
        if(ci->state.ai.type == ai::AI_TYPE_MONSTER)
        {
            f.level = ::monster::getMonsterLevel(ci->state.getMonsterType());
            return; // monsters crit at a flat 5% for 1.5x (WoW mob base)
        }
        int level = fallbacklevel, xp = 0;
        if(rpg::getstats(ci->name, level, xp)) f.level = level;
        int dexbonus = rpg::gearbonus(ci->name, rpg::ATTR_DEXTERITY) + rpg::buffbonus(ci->name, rpg::ATTR_DEXTERITY);
        int cunbonus = rpg::gearbonus(ci->name, rpg::ATTR_CUNNING) + rpg::buffbonus(ci->name, rpg::ATTR_CUNNING);
        f.critchance = rpg::stat_critchance(f.level, dexbonus);
        f.critmult = rpg::stat_critmult(f.level, cunbonus);
    }
    static void rpg_atk_defender(clientinfo *ci, rpg_atkfighter &f)
    {
        f.level = 1; f.dex = 1; f.str = 1; f.canparry = false; f.hasshield = false;
        f.critchance = 0.0f; f.critmult = 1.0f;
        if(!ci) return;
        if(ci->state.ai.type == ai::AI_TYPE_MONSTER)
        {
            f.level = ::monster::getMonsterLevel(ci->state.getMonsterType());
            f.dex = f.level; f.str = f.level;
            f.canparry = true; // mobs parry melee from the front
            return;
        }
        int level = 1, xp = 0;
        if(rpg::getstats(ci->name, level, xp)) f.level = level;
        f.dex = rpg::effectiveattr(ci->name, f.level, rpg::ATTR_DEXTERITY);
        f.str = rpg::effectiveattr(ci->name, f.level, rpg::ATTR_STRENGTH);
        char arch[32]; arch[0] = '\0';
        if(rpg::chararchetype(ci->name, arch, sizeof(arch)) && !strcmp(arch, "Warrior")) f.canparry = true;
        f.hasshield = rpg_atk_hasshield(ci->name);
    }
    // White roll (auto-attacks + "quick" fillers): one roll, precedence
    // miss > dodge > parry > glancing > block > crit > crushing > hit.
    // ismelee gates parry and block (arrows cannot be parried or
    // blocked: the WoW ranged table is miss/dodge/crit/hit). Glancing
    // is PvE melee-only (WoW): only a player/bot attacker vs a monster
    // target with a melee attack can glance, so PvP, mob attackers
    // (they crush instead), and ranged attacks never glance. Crushing
    // Blow is mob-only: only a monster attacker 3+ levels above its
    // target can crush (atk_crushchance); players and battleground bots
    // feed 0, so a player can never deal a crushing blow. Returns the
    // ATK_* outcome.
    static int rpg_atk_rollwhite(clientinfo *att, clientinfo *def, int attfallbacklevel, bool ismelee, float roll, int damage, int &outdmg)
    {
        rpg_atkfighter a, d;
        rpg_atk_attacker(att, attfallbacklevel, a);
        rpg_atk_defender(def, d);
        float miss = rpg::atk_misschance(a.level, d.level);
        float dodge = rpg::atk_dodgechance(d.dex);
        float parry = ismelee ? rpg::atk_parrychance(d.str, d.canparry) : 0.0f;
        bool attisplayer = att && att->state.ai.type != ai::AI_TYPE_MONSTER;
        bool defismonster = def && def->state.ai.type == ai::AI_TYPE_MONSTER;
        float glance = rpg::atk_glanceapplies(attisplayer, defismonster, ismelee) ? rpg::atk_glancechance(a.level, d.level) : 0.0f;
        float block = ismelee ? rpg::atk_blockchance(d.hasshield) : 0.0f;
        float crush = (att && att->state.ai.type == ai::AI_TYPE_MONSTER) ? rpg::atk_crushchance(a.level, d.level) : 0.0f;
        return rpg::atk_rollwhite(roll, miss, dodge, parry, glance, block, a.critchance, crush, a.critmult, damage, outdmg);
    }
    // Yellow roll (specials): miss roll, then dodge/parry rolls, then a
    // concurrent block roll for PHYSICAL attacks only and the crit roll.
    // Precedence: miss > dodge > parry > (block + crit, concurrent).
    // A special from the front can be dodged or parried (WoW): dodge
    // applies to any physical special (melee or ranged), parry is
    // melee-only (Warrior + monsters). Spells are never blocked, dodged,
    // or parried. A dodged/parried special deals no damage and does not
    // crit. Returns false when the attack missed or was dodged/parried
    // (outdmg 0); otherwise outdmg is the adjusted damage, and
    // crit/blocked/dodged/parried report what landed (block and crit can
    // land together, per the WoW table).
    static bool rpg_atk_rollyellow(clientinfo *att, clientinfo *def, int attfallbacklevel, bool isphysical, bool ismelee, float rollmiss, float rolldodge, float rollparry, float rollcrit, float rollblock, int damage, int &outdmg, bool &crit, bool &blocked, bool &dodged, bool &parried)
    {
        rpg_atkfighter a, d;
        rpg_atk_attacker(att, attfallbacklevel, a);
        rpg_atk_defender(def, d);
        crit = false; blocked = false; dodged = false; parried = false;
        if(rpg::atk_rollyellowmiss(rollmiss, a.level, d.level)) { outdmg = 0; return false; }
        if(isphysical && rpg::atk_rollyellowdodge(rolldodge, d.dex)) { outdmg = 0; dodged = true; return false; }
        if(isphysical && ismelee && rpg::atk_rollyellowparry(rollparry, d.str, d.canparry)) { outdmg = 0; parried = true; return false; }
        outdmg = damage;
        blocked = isphysical && rpg::atk_rollyellowblock(rollblock, d.hasshield);
        if(blocked) outdmg = int(outdmg*(100.0f - rpg::ATK_BLOCK_REDUCE_PCT)/100.0f + 0.5f);
        if(rpg::atk_rollyellowcrit(rollcrit, a.critchance))
        {
            crit = true;
            outdmg = int(outdmg*a.critmult + 0.5f);
        }
        if(outdmg < 1 && damage > 0) outdmg = 1;
        return true;
    }

    // --- RPG: no PvP outside battlegrounds (Dec 13, Ed) ---
    // The RPG world is a shared MMO map now (players visible), and
    // the standing rule is players cannot kill players outside
    // battlegrounds. True when a player-side actor (human or BG bot,
    // i.e. not a monster) would hurt another player-side target on
    // an RPG map that is not in a battleground mode. Same BG
    // definition as the ability targeting gates (bg_pvp in
    // rpg_findtarget / rpg_cast / projectiles): RPG map + CTF/KOTH/
    // TFF mode. Self-damage, monster damage either way, and FPS
    // maps are untouched.
    static bool rpg_worldnopvp(clientinfo *target, clientinfo *actor)
    {
        return target && actor && target != actor &&
               target->state.ai.type != ai::AI_TYPE_MONSTER &&
               actor->state.ai.type != ai::AI_TYPE_MONSTER &&
               rpg::mapactive(smapname) && !(m_ctf || m_koth || m_tff);
    }

    // Evade feedback (Dec 22, GM ticket #7 "spells are bugged against
    // imps"): evade immunity used to drop player damage silently, so a
    // caster kiting a mob past its leash saw spells do nothing with no
    // explanation. Tell the attacker, throttled per attacker/target
    // pair so AoE zones and DoT ticks cannot spam the chat.
    static void rpg_evadefeedback(clientinfo *actor, clientinfo *target)
    {
        struct evadenote { int actorcn; int targetcn; int last; };
        static evadenote notes[64];
        static int nextnote = 0;
        loopi(64) if(notes[i].last > 0 && notes[i].actorcn == actor->clientnum && notes[i].targetcn == target->clientnum)
        {
            if(totalmillis - notes[i].last < 3000) return;
            notes[i].last = totalmillis;
            defformatstring(msg)("\f2%s \f7is evading and takes no damage.", target->name);
            sendf(actor->clientnum, 1, "ris", N_SERVMSG, msg);
            return;
        }
        notes[nextnote].actorcn = actor->clientnum;
        notes[nextnote].targetcn = target->clientnum;
        notes[nextnote].last = totalmillis;
        nextnote = (nextnote + 1) % 64;
        defformatstring(msg)("\f2%s \f7is evading and takes no damage.", target->name);
        sendf(actor->clientnum, 1, "ris", N_SERVMSG, msg);
    }

    bool dodamage(clientinfo *target, clientinfo *actor, int damage, int gun, const vec &hitpush, bool special, int envdamage)
    {
        // No PvP outside battlegrounds (Dec 13, Ed): drop the hit
        // entirely - no damage, no N_DAMAGE, no hitpush, no combat
        // stamp. Every damage source funnels through here (ability
        // casts, projectiles, DoT ticks, AoE, stock guns, explosives,
        // flame burn ticks), so this one gate covers them all; the
        // ability targeting gates already refuse player targets in
        // the world, this is the backstop for everything else.
        if(damage > 0 && rpg_worldnopvp(target, actor)) return false;
        // --- RPG: Shattered Shield ambient spawns (additive) ---
        // No friendly fire between monsters on RPG maps. Ambient monsters crowd
        // the player and their bites land on each other; the stock "infight if
        // very angry" retaliation (zombie loyalty 1 = two friendly bites) then
        // turns the crowd into duels to the death and the respawn timer just
        // feeds the grinder. Dropping the hit entirely (no N_DAMAGE, so no
        // pain/anger reaction) keeps monsters focused on players. Player and
        // champion damage is unaffected; FPS/survival modes are untouched.
        if(damage > 0 && rpg::connected() && target && actor && target != actor &&
           target->state.ai.type == ai::AI_TYPE_MONSTER && actor->state.ai.type == ai::AI_TYPE_MONSTER &&
           rpg::mapactive(smapname))
            return false;
        // --- RPG: Shattered Shield starter tuning (Oct 21, user-approved) ---
        // The imp is the weakest ambient mob and the q1 hunt target: its
        // bite is halved on RPG maps so a level-1 character can win starter
        // hunts. Gated on the monster type name so puglins, zombies and the
        // champion are untouched. Runs before armor mitigation so the armor
        // log line shows the final numbers.
        if(damage > 0 && rpg::connected() && target && target->state.ai.type == ai::AI_TYPE_NONE &&
           actor && actor != target && actor->state.ai.type == ai::AI_TYPE_MONSTER &&
           rpg::mapactive(smapname))
        {
            const ::monster::MonsterType &mt = ::monster::getMonsterType(actor->state.getMonsterType());
            if(mt.classInfo.name && !strcmp(mt.classInfo.name, "imp"))
            {
                int newdmg = max(1, damage/3); // Dec 27: was /2, fights ended at 12-40hp pre-armor
                if(newdmg != damage) conoutf("rpg: imp bite reduced (%d -> %d)", damage, newdmg);
                damage = newdmg;
            }
            else if(actor->clientnum == rpg::championcn() && actor->botgeneration == rpg::championgen())
            {
                // Dec 27 leveling tune: champion bite halved (with HP
                // 400 -> 300 above). Measured fix8: champion dealt
                // ~21 DPS to the unarmored level 6 chain character,
                // who dealt ~32 DPS and died at 258/400 dealt.
                int newdmg = max(1, damage/2);
                if(newdmg != damage) conoutf("rpg: champion bite halved (%d -> %d)", damage, newdmg);
                damage = newdmg;
            }
        }
        // --- RPG: level-scaled monster damage (Nov 18, .142, Note 239) ---
        // A level-14 elite should be a real threat, but WEAP_BITE's flat 12
        // is crushed to ~1 by armor mitigation (stat_mitigate), so the giant
        // bites like a gnat. Monsters above level 10 hit harder: multiplier
        // (level-8)/2, so the giant (14) bites at 3x (12 -> 36 base, ~22
        // after leather-armor mitigation). Level <= 10 mobs (imp, puglin,
        // rat, zombies, juggernaut) are untouched. Runs before armor
        // mitigation so the armor log line shows the final numbers.
        if(damage > 0 && rpg::connected() && target && target->state.ai.type == ai::AI_TYPE_NONE &&
           actor && actor != target && actor->state.ai.type == ai::AI_TYPE_MONSTER &&
           rpg::mapactive(smapname))
        {
            int mlevel = ::monster::getMonsterLevel(actor->state.getMonsterType());
            if(mlevel > 10)
            {
                int mult = (mlevel - 8)/2;
                if(mult > 1)
                {
                    int newdmg = damage*mult;
                    if(newdmg != damage) conoutf("rpg: level %d monster damage scaled %dx (%d -> %d)", mlevel, mult, damage, newdmg);
                    damage = newdmg;
                }
            }
        }
        // --- RPG: WoW-style attack table, mob -> player (v0.1.146) ---
        // Monster bites are white attacks: one roll, precedence miss >
        // dodge > parry > glancing > block > crit > crushing > hit.
        // Glancing never applies here (PvE melee-only: mobs crush
        // instead, and only a player attacker vs a monster target can
        // glance). A mob 3+ levels above the player crushes 15% of the
        // time (150% damage); the roll runs
        // here (after imp-halving / level scaling, before armor
        // mitigation) because monster damage reaches dodamage through the
        // generic gun hit path, not through rpg_cast. DoT ticks and player
        // casts never have a monster actor, so this gate cannot
        // double-roll them. Player-vs-player damage is NOT rolled here:
        // ability casts roll in rpg_cast, projectiles roll at arrival in
        // rpg_projectiletick. A miss/dodge/parry lands nothing at all: the
        // function returns early (no N_DAMAGE, no push, no combat stamp),
        // matching the monster-vs-monster early return above.
        if(damage > 0 && rpg::connected() && target && target->state.ai.type == ai::AI_TYPE_NONE &&
           actor && actor != target && actor->state.ai.type == ai::AI_TYPE_MONSTER &&
           rpg::mapactive(smapname))
        {
            int outdmg = damage;
            float roll = float(rand()%10000)/100.0f;
            int outcome = rpg_atk_rollwhite(actor, target, 1, true, roll, damage, outdmg);
            if(outcome == rpg::ATK_MISS || outcome == rpg::ATK_DODGE || outcome == rpg::ATK_PARRY)
            {
                conoutf("rpg: mob '%s' %s '%s' (bite avoided, no damage)",
                        ::monster::getMonsterType(actor->state.getMonsterType()).classInfo.name,
                        rpg::atkoutcomename(outcome), target->name);
                fflush(stdout);
                return false;
            }
            if(outcome != rpg::ATK_HIT)
                conoutf("rpg: mob '%s' %s '%s' (%d -> %d)",
                        ::monster::getMonsterType(actor->state.getMonsterType()).classInfo.name,
                        rpg::atkoutcomename(outcome), target->name, damage, outdmg);
            damage = outdmg;
        }
        // --- RPG: Shattered Shield stats (milestone step 5, additive; see src/rpg/stats.h) ---
        // DDO-style PERCENTAGE mitigation: taken = raw*100/(100 + armor*10).
        // Same gating as before (monster attacker + RPG map only): PvP damage,
        // gun damage between players, and FPS modes are never touched.
        if(damage > 0 && rpg::connected() && target && target->state.ai.type == ai::AI_TYPE_NONE &&
           actor && actor != target && actor->state.ai.type == ai::AI_TYPE_MONSTER &&
           rpg::mapactive(smapname))
        {
            int newdmg = rpg::stat_mitigate(damage, rpg::armorvalue(target->name));
            if(newdmg != damage) conoutf("rpg: armor reduces %d (%d -> %d) for '%s'", damage - newdmg, damage, newdmg, target->name);
            damage = newdmg;
        }
        // --- RPG: PvP gear (Oct 31, SPEC: pvpreduce vs PLAYER damage only) ---
        // SEPARATE block from the monster-armor block above, on purpose: that
        // block's gate is monster-attacker-only (actor AI_TYPE_MONSTER), so
        // player-vs-player damage never reaches it, and this block never
        // touches monster damage. Attacker identity comes from the dodamage
        // parameters: actor is the attacking clientinfo (ability casts pass
        // cq/caster, projectiles pass the caster, gun shots pass ci), and
        // ai.type is the engine's trichotomy (ai.h: NONE = human player,
        // BOT = AI player, MONSTER = mob). Battleground bots count as
        // player-side here: they are the PvP opponents in the MVP (they
        // cast RPG abilities like players, carry normal player names, and
        // are replaced by real players as online play builds), so excluding
        // them would make the gear do nothing in the only battleground
        // games that exist yet. MONSTER attackers fail this gate and keep
        // the byte-identical computation in the block above. NULL actors
        // (e.g. orphaned DoT ticks) also fail, failing closed to old
        // behavior. RPG-map gate (mapactive) keeps FPS modes untouched.
        // Formula (see rpg::stat_mitigatepvp): armor mitigation first,
        // then the target's summed PvP percent off the mitigated value.
        if(damage > 0 && rpg::connected() && target && (target->state.ai.type == ai::AI_TYPE_NONE || target->state.ai.type == ai::AI_TYPE_BOT) &&
           actor && actor != target && (actor->state.ai.type == ai::AI_TYPE_NONE || actor->state.ai.type == ai::AI_TYPE_BOT) &&
           rpg::mapactive(smapname))
        {
            int newdmg = rpg::stat_mitigatepvp(damage, rpg::armorvalue(target->name), rpg::pvpreducevalue(target->name));
            if(newdmg != damage) conoutf("rpg: pvp gear reduces %d (%d -> %d) for '%s'", damage - newdmg, damage, newdmg, target->name);
            fflush(stdout); // Diagnostic (v0.1.65): prove the PvP gear block completed before the N_DAMAGE send.
            damage = newdmg;
        }
        // survival damage upgrade: bought damage levels scale a human's outgoing damage (dmsp only)
        if(actor && actor!=target && m_dmsp && actor->state.ai.type==ai::AI_TYPE_NONE && actor->dmgmult > 100)
            damage = damage*actor->dmgmult/100;
        if(rpg_testgod && target && target->state.ai.type == ai::AI_TYPE_NONE &&
           actor && actor != target && actor->state.ai.type == ai::AI_TYPE_MONSTER)
        {
            damage = 0; // test godmode: monsters cannot hurt players
        }
        // --- RPG: Phase 1 evade immunity (Dec 16) ---
        // A mob past its leash from home is evading by definition (the
        // owning client entered EVADE at the same line): player damage
        // does not land and does not re-engage or delay the reset.
        // Foe-side evades (mob still inside its leash) cannot be told
        // from a chase server-side, so those hits still land but the
        // client ignores them for targeting (documented limit).
        if(damage > 0 && target && actor && target != actor && rpg::connected() && rpg::mapactive(smapname)
           && target->state.ai.type == ai::AI_TYPE_MONSTER && actor->state.ai.type == ai::AI_TYPE_NONE
           && rpg_mobevading(target))
        {
            // Immune, no N_DAMAGE, no combat stamp - but never silent:
            // the attacker is told why nothing landed (ticket #7).
            conoutf("rpg: evade immunity: '%s' damage to '%s' dropped (past leash)", actor->name, target->name);
            fflush(stdout);
            rpg_evadefeedback(actor, target);
            return false;
        }
        // --- RPG: Shattered Shield mob behaviour + regen bookkeeping (Oct 20) ---
        // Any real damage between a player and a monster stamps the
        // player's combat clock (drives out-of-combat regen) and the
        // monster's engagement record (drives the leash reset).
        if(damage > 0 && target && actor && target != actor && rpg::connected() && rpg::mapactive(smapname))
        {
            if(actor->state.ai.type == ai::AI_TYPE_NONE && target->state.ai.type == ai::AI_TYPE_MONSTER)
            {
                rpg::notecombat(actor->name, totalmillis);
                rpg_behaviordamage(target, actor);
            }
            else if(actor->state.ai.type == ai::AI_TYPE_MONSTER && target->state.ai.type == ai::AI_TYPE_NONE)
            {
                rpg::notecombat(target->name, totalmillis);
                rpg_behaviordamage(actor, target);
            }
        }
        gamestate &ts = target->state;
        // NULL-actor guard (Nov 8, CTF death-crash hardening): a projectile
        // or DoT whose caster has left passes actor==NULL here, and every
        // actor deref below (N_DAMAGE, the damage credit, fragvalue, frags,
        // N_DIED, smode->died, teamkill) would segfault on it. Treat a
        // caster-less hit as a self-kill: no credit to anyone, the victim
        // loses a frag exactly like a suicide, and the flag still drops.
        // The RPG blocks above already null-check actor, so this only
        // changes the shared death/damage path.
        if(!actor) actor = target;
        // Environmental damage (drowning/fall, Dec 26) is a percent of
        // max health and ignores armor - including the stock armour
        // pool gamestate::dodamage absorbs into (Scout proof: warrior
        // armour halved a 32 fall to 16 and 13 drowning ticks to 7).
        if(envdamage) ts.health = min(ts.health - damage, ts.maxhealth);
        else ts.dodamage(damage);
        if (damage>0 && target!=actor && !isteam(target->team, actor->team)) actor->state.damage += damage;
        // BG assists: remember enemy damagers this life (10s window);
        // on death everyone except the killer earns an assist.
        if(damage>0 && actor && target!=actor && (m_ctf || m_koth || m_tff) &&
           !isteam(target->team, actor->team) &&
           (actor->state.ai.type == ai::AI_TYPE_NONE || actor->state.ai.type == ai::AI_TYPE_BOT) &&
           (target->state.ai.type == ai::AI_TYPE_NONE || target->state.ai.type == ai::AI_TYPE_BOT))
        {
            int slot = -1, oldest = 0;
            loopi(16)
            {
                if(target->state.recentdamager[i] == actor->clientnum) { slot = i; break; }
                if(target->state.recentdamager[i] < 0) { slot = i; break; }
                if(target->state.recentdamagems[i] < target->state.recentdamagems[oldest]) oldest = i;
            }
            if(slot < 0) slot = oldest;
            target->state.recentdamager[slot] = actor->clientnum;
            target->state.recentdamagems[slot] = totalmillis;
        }
        // Diagnostic (v0.1.65): bracket the N_DAMAGE broadcast — prime suspect for the .64b crash (stale bot slot in the all-clients send).
        conoutf("rpg: dodamage: pre-ndamage, target '%s' (cn %d), actor cn %d", target->name, target->clientnum, actor->clientnum);
        fflush(stdout);
        sendfnear(target->state.o, RPG_FAR_RADIUS, 1, -1, "ri7", N_DAMAGE, target->clientnum, actor->clientnum, damage, ts.armour, ts.health, gun);
        conoutf("rpg: dodamage: ndamage sent");
        fflush(stdout);
        if(target==actor) target->setpushed();
        else if(!hitpush.iszero())
        {
            ivec v = vec(hitpush).rescale(DNF);
            sendf(ts.health<=0 ? -1 : target->ownernum, 1, "ri7", N_HITPUSH, target->clientnum, gun, damage, v.x, v.y, v.z);
            target->setpushed();
        }
        if (actor!=target && isteam(actor->team, target->team)) actor->state.teamshooter = true;
        if(ts.health<=0)
        {
            // DIAGNOSTIC (v0.1.68): fine-grained death-path checkpoints, battleground maps only.
            // The CTF crash sits in the unbracketed code after a cast kills a bot; these
            // checkpoints (all with fflush) pin down which death-path section it dies in.
            // The XP/quest/loot block is skipped for bot kills (gated on monsters), so the
            // CTF-relevant sections are Embers, TFF, frags, N_DIED, smode->died, respawn.
            bool diag_bgdeath = (m_ctf || m_koth || m_tff) && rpg::mapactive(smapname);
            if(diag_bgdeath) { conoutf("rpg: death-path: start, target '%s' (cn %d), actor '%s' (cn %d)", target->name, target->clientnum, actor ? actor->name : "<none>", actor ? actor->clientnum : -1); fflush(stdout); }
            if (target->state.isInfected() && monster::providesGuts(&target->state))
            {
                const ::monster::MonsterType &zt = ::monster::getMonsterType(target->state.getMonsterType());
                actor->state.guts += zt.classInfo.maxhealth/(zt.freq > 0 ? zt.freq : 1)*2; // freq 0 = named-only types (imp/puglin; also stock rat/juggernaut): guard the division
                sendf(actor->ownernum, 1, "ri3", N_GUTS, actor->clientnum, actor->state.guts);
            }
            // --- RPG: Shattered Shield persistence (milestone steps 1+2, additive; see src/rpg) ---
            if(actor && actor!=target && target->state.ai.type==ai::AI_TYPE_MONSTER && actor->state.ai.type==ai::AI_TYPE_NONE)
            {
                rpg::unpinmonster(target->clientnum); // test pin ends with the monster
                bool rpg_leveled = false;
                int rpg_killxp = rpg::killxp(::monster::getMonsterLevel(target->state.getMonsterType()));
                int rpg_newlevel = rpg::awardxp(actor->name, rpg_killxp, &rpg_leveled);
                conoutf("rpg: kill xp %d for '%s' (monster level %d)", rpg_killxp, actor->name, ::monster::getMonsterLevel(target->state.getMonsterType()));
                rpg::events::emit(rpg::events::EV_MONSTER_KILLED, actor->name, target->name, target->clientnum);
                if(rpg_leveled)
                {
                    if(!rpg::events::emit(rpg::events::EV_LEVEL_UP, actor->name, NULL, rpg_newlevel))
                        sendservmsgf("\f2%s \f7reached RPG level \f2%d!", actor->name, rpg_newlevel);
                    // --- RPG: Shattered Shield stats (milestone step 5, additive) ---
                    // Max health follows the formula on RPG maps. Current HP is
                    // kept (no silent full heal); the client learns the new cap via
                    // N_RPG_HPMAX and refreshes its stat cache via rpg_syncinv.
                    if(rpg::mapactive(smapname))
                    {
                        int maxhp = rpg::stat_maxhp(rpg_newlevel, rpg::buffbonus(actor->name, rpg::ATTR_VITALITY) + rpg::gearbonus(actor->name, rpg::ATTR_VITALITY)) + rpg::maxhpbonusvalue(actor->name); // Phase 2: Vitality buff
                        if(actor->state.health > maxhp) actor->state.health = maxhp;
                        actor->state.maxhealth = maxhp;
                        sendf(actor->clientnum, 1, "ri2", N_RPG_HPMAX, maxhp);
                    }
                    rpg_syncinv(actor); // refresh level/xp on the client sheet
                }
                // --- RPG: quest engine v2 kill counting (additive; see src/rpg) ---
                // Generalized: a kill counts toward EVERY active quest with a
                // matching kill objective. Party shared credit preserved: the
                // killer's party members get the same counting. XP stays with
                // the killer; turn-in stays individual.
                if(rpg::mapactive(smapname) && target)
                {
                    std::vector<int> counted(rpg::questdefcount());
                    int ncounted = counted.empty() ? 0 : rpg::questonkill(actor->name, target->name, target->clientnum, true, &counted[0], (int)counted.size(), target->botgeneration);
                    if(ncounted > 0)
                    {
                        loopi(ncounted)
                        {
                            const rpg::questdef *qqd = rpg::questdefbyid(counted[i]);
                            if(!qqd) continue;
                            int have = 0, need = 0;
                            rpg::questprogress(actor->name, counted[i], have, need);
                            if(have >= need && need > 0) rpg_qmsg(actor, "Objective complete - return to the quest giver.");
                            else
                            {
                                defformatstring(qprog)("%s: %d/%d slain.", qqd->name, have, need);
                                rpg_qmsg(actor, qprog);
                            }
                        }
                        rpg_syncquest(actor);
                    }
                    rpg_party *pp = rpg_findparty(actor->name);
                    if(pp) loopi(pp->nmembers)
                    {
                        if(!strcmp(pp->members[i], actor->name)) continue;
                        clientinfo *m = rpg_findclient(pp->members[i]);
                        if(!m) continue; // offline: no live tracker to update
                        std::vector<int> mcounted(rpg::questdefcount());
                        int nmcounted = mcounted.empty() ? 0 : rpg::questonkill(m->name, target->name, target->clientnum, true, &mcounted[0], (int)mcounted.size(), target->botgeneration);
                        if(nmcounted > 0)
                        {
                            conoutf("rpg: party credit: %s %d quest(s) (killer %s)", m->name, nmcounted, actor->name);
                            loopj(nmcounted)
                            {
                                const rpg::questdef *mqqd = rpg::questdefbyid(mcounted[j]);
                                if(!mqqd) continue;
                                int have = 0, need = 0;
                                rpg::questprogress(m->name, mcounted[j], have, need);
                                if(have >= need && need > 0) rpg_qmsg(m, "Objective complete - return to the quest giver.");
                                else
                                {
                                    defformatstring(mqprog)("%s: %d/%d slain. (party credit from %s)", mqqd->name, have, need, actor->name);
                                    rpg_qmsg(m, mqprog);
                                }
                            }
                            rpg_syncquest(m);
                        }
                    }
                }
                // --- RPG: Shattered Shield inventory (milestone step 4, additive; see src/rpg) ---
                // Loot drops roll on RPG maps only, so FPS modes never see item drops.
                if(rpg::mapactive(smapname))
                {
                    // Content layer (step 0): per-type loot tables, keyed by
                    // the victim's monster class. Ambient mobs carry their
                    // class name ("zombie 3", "imp", "puglin"); the champion
                    // is a zombie variant. Anything else rolls the global
                    // fallback table, exactly as before this change.
                    const char *lootkey = NULL;
                    if(!strcmp(target->name, "imp")) lootkey = "imp";
                    else if(!strcmp(target->name, "puglin")) lootkey = "puglin";
                    else if(!strncmp(target->name, "zombie", 6) || !strcmp(target->name, "Rotting Champion")) lootkey = "zombie";
                    int loot = rpg::rollloot(lootkey);
                    if(loot >= 0)
                    {
                        int idx = rpg::spoilloot(loot, target->state.o.x, target->state.o.y, target->state.o.z, actor ? actor->name : NULL);
                        rpg::setlootborn(idx, totalmillis);
                        sendfnear(target->state.o, RPG_NEAR_RADIUS, 1, -1, "ri6", N_RPG_LOOT, idx, loot,
                                  int(target->state.o.x*DMF), int(target->state.o.y*DMF), int(target->state.o.z*DMF));
                        sendservmsgf("\f2%s \f7dropped from \f2%s\f7!", rpg::itemname(loot), target->name);
                        conoutf("rpg: loot drop #%d (%s) at (%.1f, %.1f, %.1f)", idx, rpg::itemname(loot),
                                target->state.o.x, target->state.o.y, target->state.o.z);
                    }
                    // v0.1.23: mob coin drops (MMO research: WoW mobs drop coins
                    // directly, in addition to items). Granted to the killer,
                    // not a world pickup. Amounts are copper range for early game.
                    const char *coinkey = NULL;
                    if(!strcmp(target->name, "imp")) coinkey = "imp";
                    else if(!strcmp(target->name, "puglin")) coinkey = "puglin";
                    else if(!strcmp(target->name, "Rotting Champion")) coinkey = "champion";
                    else if(!strncmp(target->name, "zombie", 6)) coinkey = "zombie";
                    // v0.1.24: fallback - any monster type not in the table above
                    // (e.g. a renamed or new variant) still drops coins at the
                    // zombie rate instead of silently dropping nothing. This
                    // block only runs for AI_TYPE_MONSTER kills, so the fallback
                    // can never fire on a player or NPC.
                    if(!coinkey) coinkey = "zombie";
                    if(coinkey && actor && actor->name[0])
                    {
                        int coins = rpg::rollcoins(coinkey);
                        if(coins > 0)
                        {
                            int newtotal = rpg::addcopper(actor->name, coins);
                            if(newtotal >= 0)
                            {
                                // v0.1.25: "ri2" (type + payload int). The old "ri" only wrote
                                // the type token, so the client read an empty buffer as 0
                                // and inventory always showed 0c despite the server log.
                                sendf(actor->clientnum, 1, "ri2", N_RPG_GOLD, newtotal);
                                sendservmsgf("\f2You found %d copper from \f2%s\f7!", coins, target->name);
                                conoutf("rpg: coin drop %dc from %s to %s (total %dc)", coins, target->name, actor->name, newtotal);
                            }
                            else conoutf("rpg: WARNING coin grant FAILED for %s (%dc from %s) - addcopper returned %d (character row missing?)", actor->name, coins, target->name, newtotal);
                        }
                    }
                }
            }
            if(diag_bgdeath) { conoutf("rpg: death-path: monster block done"); fflush(stdout); }
            // --- Battlegrounds: Embers kill reward (Nov 1, locked rates) ---
            // +10 Embers to the KILLER on a battleground kill. Gate is the
            // battleground itself: any battleground mode (7/17/18) on a
            // battleground map (mapactive covers all three maps), so
            // RPG-map monster kills, FPS modes and the RPG world never
            // reach it. GAME TIME ONLY (Nov 1, anti-exploit):
            // bg_match_active && !bg_start_active && interm <= 0 — kills
            // during the 10s start countdown or the 30s scoreboard
            // window pay nothing, same condition bg_botcast uses, so
            // nobody farms the countdown or scoreboard. Killer
            // ONLY: actor must be a distinct human player (AI_TYPE_NONE),
            // the victim a player-side client (human or bot, never a
            // monster), and the kill must not be a teamkill (isteam
            // fails it). No party/assist split: the quest block above
            // shares credit with party members, but Embers deliberately
            // do not — assist credit is UNDECIDED, so assists earn
            // nothing. A human killing a bot earns +10; a bot killer
            // banks nothing (bots get an RPG character for casting but
            // have no persistent character to bank Embers in). Write
            // via addembers (same pattern as the coin grant above) and
            // re-sync N_RPG_EMBERS so the Blasque shop display updates;
            // the earn line goes to the killer only via rpg_qmsg (the
            // private System-tab channel, N_RPG_QMSG), not a broadcast.
            if(rpg::connected() && (m_ctf || m_koth || m_tff) && rpg::mapactive(smapname) &&
               bg_match_active && !bg_start_active && interm <= 0 &&
               actor && actor != target && actor->state.ai.type == ai::AI_TYPE_NONE &&
               (target->state.ai.type == ai::AI_TYPE_NONE || target->state.ai.type == ai::AI_TYPE_BOT) &&
               !isteam(actor->team, target->team) && actor->name[0])
            {
                // Pending tally (BG cluster, Nov 3): the +10 accrues per
                // match and banks only at the scoreboard; no N_RPG_EMBERS
                // sync here, so the shop shows banked Embers only and
                // pending never inflates the spendable balance.
                bg_pending[actor->name] += 10;
                bg_match_embers[actor->name] += 10;
                rpg_qmsg(actor, "+10 Embers (pending — banked at scoreboard).");
                conoutf("rpg: battleground kill: +10 Embers pending to '%s' (victim '%s')", actor->name, target->name);
            }
            if(diag_bgdeath) { conoutf("rpg: death-path: bg embers done"); fflush(stdout); }
            // --- Battlegrounds: TFF kill points (Nov 6, locked scoring) ---
            // +14 points to the killer's TEAM on a game-time TFF kill.
            // Same gate as the Embers block above, except bots count:
            // a bot's kill scores for its team (bots are team members;
            // human-only would starve bot-heavy matches of kill
            // points). KOTH kills score nothing — hold time is the game.
            // No message per kill (the HUD banner carries the score).
            if(gamemode == BG_MODE_TFF && bg_match_active && !bg_start_active && interm <= 0 &&
               actor && actor != target &&
               (actor->state.ai.type == ai::AI_TYPE_NONE || actor->state.ai.type == ai::AI_TYPE_BOT) &&
               (target->state.ai.type == ai::AI_TYPE_NONE || target->state.ai.type == ai::AI_TYPE_BOT) &&
               !isteam(actor->team, target->team))
            {
                int kteam = ctfteamflag(actor->team);
                if(kteam >= 1 && kteam <= 2)
                {
                    bg_score[kteam-1] += BG_TFF_KILL_POINTS;
                    conoutf("bg: TFF kill: +%d to %s team (TFF %d/%d)", BG_TFF_KILL_POINTS, bg_teamname(kteam), bg_score[0], bg_score[1]);
                    // DEFERRED WIN (v0.1.68 fix): never call bg_win() from inside dodamage().
                    // bg_win() -> startintermission() resets match state while death handling
                    // (N_DIED, frags, smode->died, respawn) is still running — a re-entrancy
                    // hazard. Set the pending winner and let bg_points_tick() fire it on the
                    // next tick, after dodamage() has returned. Sync unconditionally so the
                    // HUD shows the final score immediately.
                    if(bg_score[kteam-1] >= BG_TFF_WIN_POINTS) bg_pending_winner = kteam;
                    bg_points_sync();
                }
            }
            if(diag_bgdeath) { conoutf("rpg: death-path: bg tff done"); fflush(stdout); }
            // --- Call to Arms: battleground kill quest progress (Nov 1, merged Nov 17) ---
            // Same EXACT gate as the Embers kill grant above (game time only,
            // human killer, player-side victim, no teamkills), so quest
            // progress can never pay where Embers do not. Killer ONLY, no
            // party sharing — a deliberate mirror of the Embers grant, not
            // the monster-kill block's party credit (Ed can override).
            // questonbgkill is separate from questonkill because questonkill
            // is monster-gated and never runs for player kills.
            if(rpg::connected() && (m_ctf || m_koth || m_tff) && rpg::mapactive(smapname) &&
               bg_match_active && !bg_start_active && interm <= 0 &&
               actor && actor != target && actor->state.ai.type == ai::AI_TYPE_NONE &&
               (target->state.ai.type == ai::AI_TYPE_NONE || target->state.ai.type == ai::AI_TYPE_BOT) &&
               !isteam(actor->team, target->team) && actor->name[0])
            {
                std::vector<int> counted(rpg::questdefcount());
                int ncounted = counted.empty() ? 0 : rpg::questonbgkill(actor->name, &counted[0], (int)counted.size());
                if(ncounted > 0)
                {
                    loopi(ncounted)
                    {
                        const rpg::questdef *qqd = rpg::questdefbyid(counted[i]);
                        if(!qqd) continue;
                        int have = 0, need = 0;
                        rpg::questprogress(actor->name, counted[i], have, need);
                        if(have >= need && need > 0) rpg_qmsg(actor, "Objective complete - return to the Call to Arms board.");
                        else
                        {
                            defformatstring(qprog)("%s: %d/%d enemies defeated.", qqd->name, have, need);
                            rpg_qmsg(actor, qprog);
                        }
                    }
                    rpg_syncquest(actor);
                }
            }
            if((m_ctf || m_koth || m_tff) && actor && actor != target && !isteam(actor->team, target->team))
            {
                loopi(16)
                {
                    int cn = target->state.recentdamager[i];
                    if(cn < 0 || cn == actor->clientnum) continue;
                    if(totalmillis - target->state.recentdamagems[i] > 10000) continue;
                    clientinfo *helper = getinfo(cn);
                    if(helper && !isteam(helper->team, target->team)) helper->state.assists++;
                }
            }
            target->state.deaths++;
            if(actor!=target && isteam(actor->team, target->team))
            {
                // MMO hardening (Nov 27): teamkills was counted twice for
                // one teamkill (here and again below, with addteamkill).
                // The single authoritative increment is the one below.
                if (!target->state.teamshooter)
                {
                    actor->state.teamkilled = true;
                    actor->state.guts -= 700;
                    sendf(actor->ownernum, 1, "ri3", N_GUTS, actor->clientnum, actor->state.guts);
                }
            }
            int fragvalue = smode ? smode->fragvalue(target, actor) : (target==actor || isteam(target->team, actor->team) ? -1 : 1);
            actor->state.frags += fragvalue;
            if(fragvalue>0)
            {
                int friends = 0, enemies = 0; // note: friends also includes the fragger
                if(m_teammode) loopv(clients) if(strcmp(clients[i]->team, actor->team)) enemies++; else friends++;
                else { friends = 1; enemies = clients.length()-1; }
                actor->state.effectiveness += fragvalue*friends/float(max(enemies, 1));
            }
            if(diag_bgdeath) { conoutf("rpg: death-path: pre-ndied"); fflush(stdout); }
            sendfnear(target->state.o, RPG_FAR_RADIUS, 1, -1, "ri6", N_DIED, target->clientnum, actor->clientnum, actor->state.frags, envdamage ? -2-envdamage : gun, special); // env deaths carry suicide type so client prints drowned/fell, not WEAP_FIST cut
            if(diag_bgdeath) { conoutf("rpg: death-path: ndied sent"); fflush(stdout); }
            target->position.setsize(0);
            bool didrespawn = false;
            if(diag_bgdeath) { conoutf("rpg: death-path: calling smode->died"); fflush(stdout); }
            if(smode) didrespawn = smode->died(target, actor);
            // CTF death-crash diagnostic (Nov 8, .55 follow-up): log when
            // smode->died() returns on a battleground map, so the next
            // crash log shows whether death processing got past died().
            if((m_ctf || m_koth || m_tff) && rpg::mapactive(smapname))
                conoutf("rpg: died() returned for '%s' (cn %d), killer '%s' (cn %d)",
                        target->name, target->clientnum, actor ? actor->name : "<none>", actor ? actor->clientnum : -1);
            ts.lastdeath = gamemillis;
            if(!didrespawn)
            {
                ts.state = CS_DEAD;
                ts.deadflush = ts.lastdeath + (m_koth ? 5000 : DEATHMILLIS); // Ed Dec 25: KOTH 5s respawn at team base
            }
            if(actor!=target && isteam(actor->team, target->team)) 
            {
                actor->state.teamkills++;
                addteamkill(actor, target, 1);
            }
            if(diag_bgdeath) { conoutf("rpg: death-path: done for '%s' (cn %d)", target->name, target->clientnum); fflush(stdout); }
        }
        else
        {
            if(WEAPONI(gun) == WEAP_SLIME)
            {
                AppliedWeaponEffect &e = target->effects.add();
                e.endTime = gamemillis + 2000;
                e.type = WE_SLIMED;
            }
            
            // Weapon effects are networked the next time updateEffects is called
        }
        return damage > 0;
    }

    // --- RPG: Shattered Shield ability layer (milestone step 3, additive; see src/rpg) ---
    // Server-authoritative ability casting. The client only sends (ability id,
    // client-advisory yaw); cooldown, mana, damage and target validity are all
    // decided here. Damage flows through dodamage(), so a killing blow feeds
    // the steps 1+2 XP hook exactly like a weapon kill. No game-mode logic
    // is touched. Yaw is advisory: it only steers the melee front-cone target
    // pick, never damage/cooldown/mana.

    // Line-of-sight for spells (Oct 21 fix): the old single ray (eye+12 ->
    // feet+4) hugged the ground and was blocked by any terrain bump, making
    // 45-range spells unusable at range on bumpy maps. Now test three heights
    // on the target (ankle+4, torso+14, head+24); LoS holds if ANY ray is
    // clear. raycubelos only hits world geometry, never entities, so the
    // target's own body can't block the ray.
    static bool rpg_hasspelllos(clientinfo *cq, clientinfo *t)
    {
        vec from(cq->state.o); from.z += 12.0f; // ~eye height; gamestate has no eyeheight field
        static const float heights[3] = { 4.0f, 14.0f, 24.0f };
        loopi(3)
        {
            vec to(t->state.o); to.z += heights[i];
            vec hitpos;
            if(raycubelos(from, to, hitpos)) return true;
        }
        return false;
    }

    static clientinfo *rpg_findtarget(clientinfo *cq, const rpg::abilitydef &ab, int yaw, int advisory)
    {
        // Targeting v1: an explicit client selection (advisory target clientnum)
        // is validated here (monster, alive, in range) and wins over the nearest
        // pick. The melee front-cone check is waived for an explicit target: the
        // click IS the aim ("right-click to auto-attack" works from any facing).
        // Range, line-of-sight (spells), cooldown, mana and damage stay exactly
        // as before. advisory < 0 keeps the old nearest-target behavior.
        // Battlegrounds (v0.1.40): on a battleground map, enemy-team
        // players are valid targets (PvP); everywhere else abilities hit
        // monsters only. Teammates and spectators are never valid.
        bool bg_pvp = rpg::mapactive(smapname) && (m_ctf || m_koth || m_tff);
        if(advisory >= 0)
        {
            clientinfo *t = NULL;
            loopv(clients) if(clients[i]->clientnum == advisory) { t = clients[i]; break; }
            // Stale/invalid selection (Dec 27, Ed .223 playtest: Magi
            // targeted spells would not cast in battlegrounds while AoE
            // worked): a selection carried in from the world (a friendly
            // player right-clicked there), a dead target, or a gone
            // clientnum must not silently block every targeted cast.
            // Fall through to the nearest-target pick below, exactly as
            // advisory < 0 does. A live valid enemy selection still
            // wins, and a live valid enemy beyond range still fails
            // here so the Out of Range toast path stays honest.
            bool valid = t && t != cq && t->state.state == CS_ALIVE && t->state.health > 0 &&
                (t->state.ai.type == ai::AI_TYPE_MONSTER ||
                 (bg_pvp && t->state.ai.type != ai::AI_TYPE_MONSTER && !isteam(t->team, cq->team)));
            if(valid)
            {
                vec delta(t->state.o);
                delta.sub(cq->state.o);
                if(!rpg_testforcerange_srv && delta.magnitude() > ab.range) return NULL; // TEST-ONLY bypass
                if(!ab.melee && !rpg_hasspelllos(cq, t)) return NULL; // no line of sight
                return t;
            }
        }
        clientinfo *best = NULL;
        float bestdist = ab.range;
        vec fwd(-sinf(yaw*RAD), cosf(yaw*RAD), 0); // engine yaw->facing convention, cf. vec(yaw, pitch)
        loopv(clients)
        {
            clientinfo *t = clients[i];
            if(t == cq) continue;
            if(t->state.ai.type == ai::AI_TYPE_MONSTER) { /* monster: always a candidate */ }
            else if(!(bg_pvp && !isteam(t->team, cq->team))) continue; // monsters only, unless BG PvP vs an enemy player
            if(t->state.state != CS_ALIVE || t->state.health <= 0) continue;
            vec delta(t->state.o);
            delta.sub(cq->state.o);
            float dist = delta.magnitude();
            if(dist > ab.range) continue;
            if(ab.melee)
            {
                if(dist > 0.75f) // standing on the caster counts as "in front"
                {
                    vec dir(delta);
                    dir.normalize();
                    if(fwd.dot(dir) < 0.5f) continue; // ~60-degree front cone
                }
            }
            else if(!rpg_hasspelllos(cq, t)) continue; // no line of sight
            if(!best || dist < bestdist) { best = t; bestdist = dist; }
        }
        return best;
    }

    // Out-of-range toast (Dec 23, Ed): ALL spells/abilities, ALL
    // classes. A cast that fails only because its target is beyond
    // the ability's range must say so on the HUD ("Out of Range"
    // toast), not only in the System tab. Covers every delivery that
    // has a cast range: instant + projectile (Warrior/Ranger/Magi/
    // basic, via rpg_cast), ground AoE (Magi/Ranger, via
    // rpg_castground's point check), and cone (Warrior Sweeping Blow,
    // via rpg_castcone). Self burst (Arcane Nova, range 0, centred on
    // the caster) has no cast range to be outside of.
    // True when: the advisory selection is a live valid target
    // (monster, or BG enemy player) beyond range; or, with no
    // selection, a live valid target the cast would have picked
    // (melee front cone / spell line-of-sight, mirroring
    // rpg_findtarget) sits beyond range but within twice range, so
    // casting at a mob just past max range toasts while casting in
    // town with mobs across the map does not. Dead/invalid/LOS
    // failures keep their existing messages.
    static bool rpg_targetoutofrange(clientinfo *cq, const rpg::abilitydef &ab, int yaw, int advisory)
    {
        if(ab.range <= 0 || rpg_testforcerange_srv) return false;
        bool bg_pvp = rpg::mapactive(smapname) && (m_ctf || m_koth || m_tff);
        if(advisory >= 0)
        {
            clientinfo *t = NULL;
            loopv(clients) if(clients[i]->clientnum == advisory) { t = clients[i]; break; }
            if(!t || t == cq) return false;
            if(t->state.ai.type == ai::AI_TYPE_MONSTER) { /* monster: always a candidate */ }
            else if(!(bg_pvp && t->state.ai.type != ai::AI_TYPE_MONSTER && !isteam(t->team, cq->team))) return false;
            if(t->state.state != CS_ALIVE || t->state.health <= 0) return false;
            vec delta(t->state.o);
            delta.sub(cq->state.o);
            return delta.magnitude() > ab.range;
        }
        vec fwd(-sinf(yaw*RAD), cosf(yaw*RAD), 0);
        loopv(clients)
        {
            clientinfo *t = clients[i];
            if(!t || t == cq) continue;
            if(t->state.ai.type == ai::AI_TYPE_MONSTER) { /* monster: always a candidate */ }
            else if(!(bg_pvp && !isteam(t->team, cq->team))) continue;
            if(t->state.state != CS_ALIVE || t->state.health <= 0) continue;
            vec delta(t->state.o);
            delta.sub(cq->state.o);
            float dist = delta.magnitude();
            if(dist <= ab.range || dist > ab.range * 2.0f) continue;
            if(ab.melee)
            {
                vec dir(delta);
                dir.normalize();
                if(fwd.dot(dir) < 0.5f) continue; // outside the front cone the cast would pick from
            }
            else if(!rpg_hasspelllos(cq, t)) continue;
            return true;
        }
        return false;
    }

    // --- RPG: Shattered Shield quest chain v1 (additive; see src/rpg) ---
    // Quest dialogue + state machine, server-authoritative. Dialogue lines go
    // --- RPG: quest engine v2 + dialogue (server-authoritative) ---
    // Dialogue runs as server session-state: the server picks the node from
    // the npc's graph, sends node text + response buttons (N_RPG_DIALOG);
    // the client sends back only a button index (N_RPG_RESPOND). Conditions
    // and actions are the CLOSED vocabularies from the quest data - dialogue
    // data can never execute arbitrary script. Sessions close on walk-away
    // (range re-checked on respond), death/disconnect, or explicit close.
    // Quest state persists in rpg.db (write-through); turn-in re-validates
    // the objective server-side (no double turn-in).
    // Social action toast (Dec 16, Ed): friend/clan/party/mute/block
    // results were System-tab only, invisible while the social window
    // is open. Same HUD notice as the purchase pop-up: yellow success
    // (\f2), red failure. rpg_qtoast keeps the System line too.
    static void rpg_toast(clientinfo *cq, bool ok, const char *msg)
    {
        if(!cq || !msg || !msg[0]) return;
        if(ok) { defformatstring(m)("\f2%s", msg); sendf(cq->clientnum, 1, "ris", N_RPG_NOTICE, m); }
        else sendf(cq->clientnum, 1, "ris", N_RPG_NOTICE, msg);
    }
    static void rpg_qtoast(clientinfo *cq, bool ok, const char *msg)
    {
        rpg_qmsg(cq, msg);
        rpg_toast(cq, ok, msg);
    }
    static void rpg_qmsg(clientinfo *cq, const char *line)
    {
        // Chat Phase B: system lines ride the typed packet (sender -1);
        // the client routes them to the System tab exactly as QMSG did.
        rpg_sendchat(cq, CHAT_MSG_SYSTEM, -1, "", line);
    }

    // Event bus proof subscriber (Godot item 5): the level-up
    // broadcast is a handler on EV_LEVEL_UP, registered in
    // serverinit. Emit sites fall back to the direct broadcast when
    // no handler ran, so behavior is identical either way.
    static void rpg_levelup_broadcast(const rpg::events::event &ev, void *)
    {
        sendservmsgf("\f2%s \f7reached RPG level \f2%d!", ev.actor, ev.a);
    }

    // Shared level-up handling (broadcast + hpmax sync on RPG maps).
    static void rpg_levelupfx(clientinfo *cq, int newlevel)
    {
        if(!cq || newlevel <= 0) return;
        if(!rpg::events::emit(rpg::events::EV_LEVEL_UP, cq->name, NULL, newlevel))
            sendservmsgf("\f2%s \f7reached RPG level \f2%d!", cq->name, newlevel);
        if(rpg::mapactive(smapname))
        {
            int maxhp = rpg::stat_maxhp(newlevel, rpg::buffbonus(cq->name, rpg::ATTR_VITALITY) + rpg::gearbonus(cq->name, rpg::ATTR_VITALITY)) + rpg::maxhpbonusvalue(cq->name); // Phase 2: Vitality buff
            if(cq->state.health > maxhp) cq->state.health = maxhp;
            cq->state.maxhealth = maxhp;
            sendf(cq->clientnum, 1, "ri2", N_RPG_HPMAX, maxhp);
        }
    }

    // Objective display text for one quest (tracker + journal):
    // every objective of the stage, "; "-joined (multi-objective).
    static void rpg_questobjtext(const char *name, int qid, char *out, int outlen)
    {
        if(out && outlen > 0) out[0] = '\0';
        const rpg::questdef *qd = rpg::questdefbyid(qid);
        if(!qd) return;
        int st = rpg::queststate(name, qid);
        const rpg::queststage *qs = rpg::queststageof(qd, st);
        if(!qs) return;
        loopi((int)qs->objectives.size())
        {
            const rpg::questobjective &ob = qs->objectives[i];
            string part; part[0] = '\0'; // formatstring needs MAXSTRLEN
            int have = 0, need = 0;
            rpg::questprogress(name, qid, have, need);
            switch(ob.objtype)
            {
                case rpg::QOBJ_KILL:
                {
                    int h = rpg::questkills(name, qid); if(h > ob.objcount) h = ob.objcount;
                    formatstring(part)("%d/%d slain", h, ob.objcount);
                    break;
                }
                case rpg::QOBJ_BGKILL:
                {
                    int h = rpg::questkills(name, qid); if(h > ob.objcount) h = ob.objcount;
                    formatstring(part)("%d/%d enemies defeated", h, ob.objcount);
                    break;
                }
                case rpg::QOBJ_BGWIN:
                {
                    int h = rpg::questkills(name, qid); if(h > ob.objcount) h = ob.objcount;
                    formatstring(part)("%d/%d battleground wins", h, ob.objcount);
                    break;
                }
                case rpg::QOBJ_BGWINALL:
                    formatstring(part)("%d/%d modes won", have, need);
                    break;
                case rpg::QOBJ_COLLECT:
                {
                    int iid = rpg::finditem(ob.objarg);
                    int h = rpg::itemcount(name, ob.objarg); if(h > ob.objcount) h = ob.objcount;
                    string iname; copystring(iname, iid >= 0 ? rpg::item(iid).name : ob.objarg, sizeof(iname)); // plain: \f codes lose backslash in transit, journal showed "s 7...S"
                    { char *r = iname, *w = iname; while(*r) { if(r[0] == '\x5c' && r[1] == 'f' && r[2]) r += 3; else *w++ = *r++; } *w = '\0'; }
                    formatstring(part)("%s: %d/%d", iname, h, ob.objcount);
                    break;
                }
                case rpg::QOBJ_FETCH:
                {
                    char item[64]; int amount = 0;
                    if(rpg::repeatableget(name, qid, item, sizeof(item), &amount))
                    {
                        int iid = rpg::finditem(item);
                        int h = rpg::itemcount(name, item);
                        if(h > amount) h = amount;
                        string iname; copystring(iname, iid >= 0 ? rpg::item(iid).name : item, sizeof(iname));
                        { char *r = iname, *w = iname; while(*r) { if(r[0] == '\x5c' && r[1] == 'f' && r[2]) r += 3; else *w++ = *r++; } *w = '\0'; }
                        formatstring(part)("%dx %s (%d/%d)", amount, iname, h, amount);
                    }
                    break;
                }
                case rpg::QOBJ_GATHER:
                {
                    int iid = rpg::finditem(ob.objarg);
                    int h = rpg::questkills(name, qid); if(h > ob.objcount) h = ob.objcount;
                    // Plain name: itemname() wraps \fs rarity color codes,
                    // which garble in the Lua journal objective line.
                    formatstring(part)("%d/%d %s gathered", h, ob.objcount, iid >= 0 ? rpg::item(iid).name : ob.objarg);
                    break;
                }
                case rpg::QOBJ_TALK:
                {
                    int ni = rpg::npcindexbyid(ob.objarg);
                    const rpg::npcdef *nd = ni >= 0 ? rpg::npcat(ni) : NULL;
                    formatstring(part)("Talk to %s", nd ? nd->name : ob.objarg);
                    break;
                }
                default: break;
            }
            if(!part[0]) continue;
            if(out[0]) strncat(out, "; ", outlen - strlen(out) - 1);
            strncat(out, part, outlen - strlen(out) - 1);
        }
    }

    static void rpg_syncquest(clientinfo *cq) // push quest state to one client
    {
        if(!rpg::connected() || !cq) return;
        int nq = rpg::questdefcount();
        loopi(nq)
        {
            const rpg::questdef *qd = rpg::questdefbyindex(i);
            int st = rpg::queststate(cq->name, qd->qid);
            int have = 0, need = 0;
            rpg::questprogress(cq->name, qd->qid, have, need);
            // Pool (Dec 11, protocol 279): server-derived
            // available/active/completed so client markers/board
            // never evaluate dialogue conditions themselves.
            sendf(cq->clientnum, 1, "ri6", N_RPG_QUEST, qd->qid, st, have, need,
                  rpg::questpoolof(cq->name, qd->qid));
            // MAXSTRLEN, not 160: rpg_questobjtext formats via formatstring(),
            // which assumes a MAXSTRLEN buffer and unconditionally writes the
            // terminator at [MAXSTRLEN-1] (tools.h vformatstring). A 160-byte
            // buffer let that NUL land 99 bytes past the end, corrupting the
            // caller's stack (dodamage's spilled target pointer) and crashing
            // the loot/N_DIED sendfnear on any quest-credit kill.
            char objtext[MAXSTRLEN];
            rpg_questobjtext(cq->name, qd->qid, objtext, sizeof(objtext));
            sendf(cq->clientnum, 1, "riis", N_RPG_QTEXT, qd->qid, objtext);
        }
    }

    // Abandon quest (Dec 11): journal Abandon button. Server
    // validates (active quests only; completed refuse), resets
    // progress via rpg::questabandon (repeatable cooldown + fetch
    // roll preserved, so no re-roll farming), reports, re-syncs.
    static void rpg_questabandon(clientinfo *cq, int qid)
    {
        if(!rpg::connected() || !cq) return;
        if(cq->state.ai.type != ai::AI_TYPE_NONE) return;
        if(!rpg::mapactive(smapname)) return;
        const rpg::questdef *qd = rpg::questdefbyid(qid);
        if(qd && rpg::questabandon(cq->name, qid))
        {
            defformatstring(msg)("Quest abandoned: %s", qd->name);
            rpg_qmsg(cq, msg);
        }
        else rpg_qmsg(cq, "That quest cannot be abandoned.");
        rpg_syncquest(cq);
    }

    // Quest sharing (Dec 29 audit, WoW-style): an active quest can be
    // shared with party members who are eligible (structured level/
    // prerequisite/cooldown gates, not active/completed). The target
    // gets a toast and accepts or declines (/qaccept, /qdecline, or
    // the journal Share button sends the share). Pending shares are
    // session state only, like party invites; expiry 120s.
    struct rpg_qsharepending { string sharer; int qid; int expires; };
    static std::map<std::string, rpg_qsharepending> rpg_qshares; // by target name
    static void rpg_questshare(clientinfo *cq, int action, int qid)
    {
        if(!rpg::connected() || !cq || !cq->name[0]) return;
        if(cq->state.ai.type != ai::AI_TYPE_NONE) return;
        if(!rpg::mapactive(smapname)) return;
        if(action == 1 || action == 2) // accept / decline a pending share
        {
            std::map<std::string, rpg_qsharepending>::iterator it = rpg_qshares.find(cq->name);
            if(it == rpg_qshares.end() || totalmillis > it->second.expires)
            { rpg_qshares.erase(cq->name); rpg_qmsg(cq, "No quest share is waiting."); return; }
            int sqid = it->second.qid;
            string sharer; copystring(sharer, it->second.sharer, sizeof(sharer));
            rpg_qshares.erase(it);
            const rpg::questdef *qd = rpg::questdefbyid(sqid);
            clientinfo *from = rpg_findclient(sharer);
            if(action == 2)
            {
                defformatstring(m)("You declined %s.", qd ? qd->name : "the quest");
                rpg_qmsg(cq, m);
                if(from) { defformatstring(m2)("%s declined %s.", cq->name, qd ? qd->name : "the quest"); rpg_qmsg(from, m2); }
                return;
            }
            if(!qd || !rpg::questeligible(cq->name, sqid))
            { rpg_qmsg(cq, "You cannot take that quest right now."); return; }
            rpg::questsetstage(cq->name, sqid, 1);
            // Rolled fetch quests roll on accept, same as dialogue.
            const rpg::queststage *qs = rpg::queststageof(qd, 1);
            if(qs) loopi((int)qs->objectives.size())
                if(qs->objectives[i].objtype == rpg::QOBJ_FETCH) rpg::repeatableroll(cq->name, sqid);
            defformatstring(m)("Quest accepted: %s", qd->name);
            rpg_qtoast(cq, true, m);
            if(from) { defformatstring(m2)("%s accepted %s.", cq->name, qd->name); rpg_qmsg(from, m2); }
            rpg_syncquest(cq);
            return;
        }
        // action 0: share qid with eligible party members
        const rpg::questdef *qd = rpg::questdefbyid(qid);
        if(!qd) return;
        int st = rpg::queststate(cq->name, qid);
        if(st <= 0 || st == qd->finalstage)
        { rpg_qmsg(cq, "You can only share a quest you are on."); return; }
        rpg_party *party = rpg_findparty(cq->name);
        if(!party) { rpg_qmsg(cq, "You are not in a party."); return; }
        int sent = 0;
        loopi(party->nmembers)
        {
            if(!strcmp(party->members[i], cq->name)) continue;
            clientinfo *m = rpg_findclient(party->members[i]);
            if(!m || !rpg::questeligible(m->name, qid)) continue;
            rpg_qsharepending pend;
            copystring(pend.sharer, cq->name, sizeof(pend.sharer));
            pend.qid = qid; pend.expires = totalmillis + 120000;
            rpg_qshares[std::string(m->name)] = pend;
            defformatstring(msg)("%s wants to share quest: %s. Type /qaccept to accept, /qdecline to decline.", cq->name, qd->name);
            rpg_qtoast(m, true, msg);
            sent++;
        }
        if(sent > 0) { defformatstring(m)("Shared %s with %d party member(s).", qd->name, sent); rpg_qmsg(cq, m); }
        else rpg_qmsg(cq, "No party member can take that quest right now.");
    }

    // Bundle (Oct 28): HUD buff display sync. Clear marker first, then one
    // message per active buff — the client replaces incrementally, so a
    // re-sync never leaves a stale icon. Called on buff use, on expiry,
    // and on every map change (the changemap reload block), which covers
    // connect/reconnect freshness: buffs are cleared server-side on
    // logout, so a reconnect + map load re-syncs empty.
    static void rpg_syncbuffs(clientinfo *cq)
    {
        if(!rpg::connected() || !cq) return;
        sendf(cq->clientnum, 1, "ri3", N_RPG_BUFFS, -1, 0); // clear all
        int attrs[8], mags[8], secs[8];
        int n = rpg::bufflist(cq->name, attrs, mags, secs, 8);
        loopi(n)
        {
            int expires = (int)time(NULL) + secs[i];
            // v0.1.37: magnitude rides along (was computed then dropped) so the
            // buff-row hover tooltip can show "+N Strength" without guessing tier.
            sendf(cq->clientnum, 1, "ri4", N_RPG_BUFFS, attrs[i], expires, mags[i]);
        }
    }

    // --- Battlegrounds (v0.1.40): queue + match flow, server side ---
    // Queue flow: Abbott dialogue -> queue forms (45s countdown, or
    // 10s once full) and reserves a pool instance immediately; the
    // instance loads the mode/map during the countdown -> members are
    // redirected at queue end -> 10s start countdown on the instance
    // -> match -> 30s scoreboard -> redirect back to the world.
    // Concurrent queues (different modes, or overflow past full) each
    // reserve their own instance; no idle instance = the queue waits
    // and retries instead of dissolving (load balancing, Dec 13).
    // Queue/match state is declared near the top of this file (before
    // checkpausegame/changemap, which reference it).

    static bool bg_clientlive(int cn)
    {
        loopv(clients) if(clients[i]->clientnum == cn) return true;
        return false;
    }

    // Join the queue for mode `modestr` ("ctf" today). Called from the
    // ACT_BGQUEUE dialogue action. False on refusal (dialogue closes;
    // a SERVMSG tells the player why).
    // Battlegrounds bots (v0.1.40, Slice 3): fill teams so games are
    // always full. Normal player names from a fixed pool (stable across
    // matches, so their level-1 RPG rows are reused, not multiplied).
    // All Slice 3 bots are Magi casting Spark Bolt: the one ranged
    // ability path that validates end to end (class gate + mana +
    // cooldown + PvP targeting). Warrior/Ranger bot classes are
    // follow-up work, not faked here. Teams are left for autoteam()
    // at the match changemap, which balances every client by rank.
    static const char *bg_botnames[] = { "Aldric", "Brenna", "Cedric", "Delia", "Edric", "Fenna", "Gareth", "Helene", "Ivo", "Janna", "Kellan", "Lira" };
    static void bg_deleteonebot(int cn)
    {
        clientinfo *bi = getinfo(cn);
        if(bi)
        {
            string botname;
            copystring(botname, bi->name);
            aiman::deleteai(bi);
            if(rpg::connected()) rpg::chardelete(botname);
        }
        bg_bots.removeobj(cn);
    }
    static void bg_deletebots()
    {
        // Queue-end cleanup (test-fixes follow-up, Nov 3, Ed: bot rows
        // accumulated forever). Each bot's character rows are deleted
        // here, so a run leaves no residue. SAFE only because bg_fillbots
        // below never picks a name that already has a row: every row
        // deleted here was created by this fill, never a real character.
        // Legacy rows from before this guard stay (hidden by the select
        // filter); removing them is a separate one-time step.
        while(!bg_bots.empty()) bg_deleteonebot(bg_bots[0]);
    }
    static int bg_humancount()
    {
        int humans = 0;
        loopv(clients) if(clients[i] && clients[i]->connectionState == CONNECTION_STATE_CONNECTED && clients[i]->state.ai.type == ai::AI_TYPE_NONE && clients[i]->state.state != CS_SPECTATOR) humans++;
        return humans;
    }
    // Join flow (Ed, Dec 28 .224): bots fill as soon as the first
    // redirected human connects, while that human is still loading, so
    // the load lands in a populated battleground. A queue member who
    // arrives after the fill therefore makes the roster exceed the
    // 10v10 capacity; trim the excess bot from the larger team so the
    // match stays at capacity and balanced instead of growing a side.
    static void bg_trimexcessbots()
    {
        while(!bg_bots.empty() && bg_humancount() + bg_bots.length() > bg_bot_teamsize*2)
        {
            int teamcount[2] = { 0, 0 };
            loopv(clients)
            {
                clientinfo *ci = clients[i];
                if(!ci || ci->state.state == CS_SPECTATOR) continue;
                if(isteam(ci->team, TEAM_0)) teamcount[0]++;
                else if(isteam(ci->team, TEAM_1)) teamcount[1]++;
            }
            const char *bigteam = teamcount[0] >= teamcount[1] ? TEAM_0 : TEAM_1;
            int pick = -1;
            loopvrev(bg_bots)
            {
                clientinfo *bi = getinfo(bg_bots[i]);
                if(bi && isteam(bi->team, bigteam)) { pick = bg_bots[i]; break; }
            }
            if(pick < 0) pick = bg_bots.last();
            conoutf("bg: trimming excess bot cn %d (late human join, roster over capacity)", pick);
            bg_deleteonebot(pick);
        }
    }
    static void bg_fillbots()
    {
        int humans = 0;
        // Server stability (Nov 28): count only connected humans; a
        // still-connecting client must not shrink the bot fill.
        loopv(clients) if(clients[i] && clients[i]->connectionState == CONNECTION_STATE_CONNECTED && clients[i]->state.ai.type == ai::AI_TYPE_NONE && clients[i]->state.state != CS_SPECTATOR) humans++;
        int want = bg_bot_teamsize*2 - humans;
        if(want <= 0) return;
        loopi(want)
        {
            const char *name = NULL;
            loopk(sizeof(bg_botnames)/sizeof(bg_botnames[0]))
            {
                bool used = false;
                loopv(clients) if(!strcmp(clients[i]->name, bg_botnames[k])) { used = true; break; }
                // Never reuse a name that already has a character row:
                // the bot would inherit that character (and re-archetype
                // it to Magi), and bg_deletebots would then delete it.
                // This also means pre-guard legacy bot rows are skipped
                // (they stay hidden by the select filter), shrinking the
                // usable pool by that count until a one-time cleanup.
                if(!used && rpg::connected() && rpg::charexists(bg_botnames[k])) used = true;
                if(!used) { name = bg_botnames[k]; break; }
            }
            // Phase 2 (v0.1.47 notes fix 6): the pool is exhausted by
            // STALE rows. A mid-match L-leave or a full quit never ran
            // the queue-end cleanup, so leaked bot rows blocked every
            // pool name and the next fill produced zero bots. Reclaim
            // the first pool name no live client holds: delete its
            // stale row, then reuse the name. Pool names are
            // bot-reserved (the character select filter hides them),
            // so no reachable character is ever deleted here.
            if(!name && rpg::connected())
            {
                loopk(sizeof(bg_botnames)/sizeof(bg_botnames[0]))
                {
                    bool held = false;
                    loopv(clients) if(!strcmp(clients[i]->name, bg_botnames[k])) { held = true; break; }
                    if(held) continue;
                    if(rpg::charexists(bg_botnames[k]))
                    {
                        rpg::chardelete(bg_botnames[k]);
                        conoutf("bg: reclaimed stale bot row '%s'", bg_botnames[k]);
                        name = bg_botnames[k];
                        break;
                    }
                }
            }
            if(!name) break; // name pool exhausted
            clientinfo *bi = aiman::addai(75, -1, ai::AI_TYPE_BOT);
            if(!bi) break;
            copystring(bi->name, name, MAXNAMELEN+1);
            bg_bots.add(bi->clientnum);
            // RPG character so casts validate (level 1 + starter kit),
            // then a class archetype, round-robin Warrior/Ranger/Magi
            // (Ed, .46 notes: each class casts its own spells, and
            // bots must not all do the same thing). The class gate
            // on the server checks this stored archetype, and the
            // client bot cast picks its spell list from it. The name
            // is set before the next refresh sends N_INITAI, so
            // clients keep the server name instead of generating one.
            static const char *bg_botclasses[] = { "Warrior", "Ranger", "Magi" };
            static int bg_botclassidx = 0;
            const char *botarch = bg_botclasses[bg_botclassidx++ % 3];
            if(rpg::connected())
            {
                rpg::onconnect(name);
                // Bot flag (Nov 13, v0.1.99 playtest: bots on the select
                // screen): mark the row as a bot so charlist excludes it
                // by data instead of by name. Without this, a bot row is
                // indistinguishable from a player character and the select
                // screen lists it (the name-pool filter only covers the
                // 12 BG names, not the bots-repo world bots Wren/Kestrel/
                // Lark that share this DB).
                rpg::setbot(name, true);
                rpg::setarchetype(name, botarch);
                // Model to match the archetype (bot weapon fix, Nov 10):
                // onconnect creates the bot row with an empty appearance,
                // so the bot rendered (and, via classfor, equipped) as the
                // wrong class — Magi holding maces, Rangers holding swords.
                // Set the model dir and the server-side playermodel index
                // (game_fps.cfg playermodeldir: 0 ranger_male, 2 warrior_male_dwarf,
                // 4 wizard_male) so the bot looks and equips as its class.
                // The class weapon equip below then passes the weapon gate.
                const char *botmodel = "warrior_male_dwarf";
                int botpm = 2;
                if(!strcmp(botarch, "Ranger")) { botmodel = "ranger_male"; botpm = 0; }
                else if(!strcmp(botarch, "Magi")) { botmodel = "wizard_male"; botpm = 4; }
                rpg::setmodel(name, botmodel);
                bi->state.playermodel = botpm;
                // Class weapon in hand (onconnect's starter kit derives
                // from the bot's model, not its archetype, so it would
                // leave every bot on the puglin stick): Ranger gets the
                // wooden bow, Magi the wooden staff, Warrior the sword
                // (starter kit). A refused equip is logged (it used to fail
                // silently, which is how the wrong weapons went unnoticed).
                if(!strcmp(botarch, "Ranger") && rpg::additem(name, "wooden_bow", 1))
                {
                    if(!rpg::equipitem(name, "wooden_bow")) conoutf("bg: WARNING: bot '%s' (Ranger) could not equip wooden_bow: %s", name, rpg::equipdeny());
                }
                else if(!strcmp(botarch, "Magi") && rpg::additem(name, "wooden_staff", 1))
                {
                    if(!rpg::equipitem(name, "wooden_staff")) conoutf("bg: WARNING: bot '%s' (Magi) could not equip wooden_staff: %s", name, rpg::equipdeny());
                }
                // Starter armor (Nov 18, .139 Note 200): bots spawned with
                // only the starter weapon, so they fought naked (bare chest
                // and legs, just underwear). Give each class its basic armor
                // set and equip it, so battleground bots look dressed.
                const char *botarmor[3] = { NULL, NULL, NULL };
                if(!strcmp(botarch, "Ranger")) { botarmor[0] = "ranger_tunic"; botarmor[1] = "ranger_pants"; botarmor[2] = "ranger_boots"; }
                else if(!strcmp(botarch, "Warrior")) { botarmor[0] = "plate_tunic"; botarmor[1] = "plate_leggings"; botarmor[2] = "plate_boots"; }
                else if(!strcmp(botarch, "Magi")) { botarmor[0] = "cloth_tunic"; botarmor[1] = "cloth_leggings"; botarmor[2] = "cloth_boots"; }
                loopi(3) if(botarmor[i] && rpg::additem(name, botarmor[i], 1))
                {
                    if(!rpg::equipitem(name, botarmor[i])) conoutf("bg: WARNING: bot '%s' (%s) could not equip %s: %s", name, botarch, botarmor[i], rpg::equipdeny());
                }
                // Nov 18 (.140, Note 223): the bot kit was equipped
                // server-side but never broadcast. rpg::equipitem is the
                // low-level equip; only the N_RPG_EQUIP handler calls
                // rpg_sendvwep/rpg_sendarmor, so clients never learned
                // the bots were wearing armor and rendered them naked
                // (bare chest and legs). Broadcast the kit so every
                // client renders the bot dressed.
                rpg_sendvwep(bi);
                rpg_sendarmor(bi);
            }
            conoutf("bg: bot '%s' (%s, cn %d) joins the battleground", name, botarch, bi->clientnum);
        }
    }

    // Battleground bot team assignment (v0.1.54 notes fix, Ed Nov 8):
    // safety net at match start: assign every teamless bot via
    // chooseteam() (smallest team) and broadcast N_SETTEAM, then run
    // balanceteams() to even the sides. Bots already on a team are
    // left alone; only the empty-team fillbots are assigned here.
    // (Was the primary fix when fillbots ran on rpg_01, where addai()
    // leaves the team empty; since the Nov 8 rewire the fill runs on
    // the BG map itself, where addai() assigns teams directly, so this
    // normally finds nothing to do — kept as the balance guarantee.)
    static void bg_assignbotteams()
    {
        loopv(bg_bots)
        {
            clientinfo *bi = getinfo(bg_bots[i]);
            if(!bi || bi->team[0]) continue;
            const char *team = aiman::chooseteam();
            if(!team || !team[0]) continue;
            if(bi->state.state == CS_ALIVE && smode) smode->changeteam(bi, bi->team, team);
            copystring(bi->team, team, MAXTEAMLEN+1);
            sendf(-1, 1, "riisi", N_SETTEAM, bi->clientnum, bi->team, 0);
            conoutf("bg: bot '%s' assigned to team '%s'", bi->name, bi->team);
        }
        aiman::balanceteams();
    }

    // Activate a match on the map/mode already loaded on this
    // instance: clean result state, bot fill, team balance, point
    // reset and a fresh match clock. Shared by the load-into-countdown
    // join (fill runs while the first human is still loading) and the
    // changemap fallback (fill runs at load completion). The caller
    // decides when the countdown itself starts.
    static void bg_activate_match()
    {
        bg_match_active = true;
        // Step E: a new match starts clean. Any result from the
        // previous match was reported to the master by Lua during the
        // scoreboard (and cleared there); if it was not reported
        // (master down), it is dropped here rather than leaking its
        // Embers into this match's result.
        bg_match_results.shrink(0);
        bg_match_winner = 0;
        bg_match_score1 = 0;
        bg_match_score2 = 0;
        bg_match_ended_at = 0;
        bg_match_results_ready = false;
        bg_pending.clear();
        bg_match_embers.clear();
        loopv(clients) if(clients[i])
        {
            gamestate &gs = clients[i]->state;
            gs.frags = gs.flags = gs.deaths = gs.teamkills = gs.shotdamage = gs.damage = 0;
            gs.assists = gs.objectives = 0;
            loopj(16) { gs.recentdamager[j] = -1; gs.recentdamagems[j] = 0; }
        }
        if(!bg_botfilled) { bg_botfilled = true; bg_fillbots(); }
        bg_assignbotteams();
        bg_trimexcessbots();
        bg_points_reset(gamemode, smapname);
        gamemillis = 0;
        gamelimit = (m_overtime ? 15 : 10)*60000;
        interm = 0;
        nextexceeded = 0;
        // No N_TIMEUP here: the client clock runs from receipt, so
        // sending it at activation would burn load+countdown time off
        // the HUD timer. bg_tick sends it when the countdown ends
        // and play actually starts (gamemillis is frozen until then).
    }
    static void bg_start_countdown()
    {
        // Chips read 0 through the countdown (Dec 28, Scout a153061):
        // wipe any point state accrued before the freeze above could
        // apply and force-sync the clean state, so no stale progress
        // survives into the countdown display.
        if(m_koth || m_tff) bg_points_reset(gamemode, smapname);
        bg_start_active = true;
        bg_start_until = totalmillis + 10000;
        pausegame(true);
        sendf(-1, 1, "ri2", N_BG_START, 10);
        conoutf("bg: match countdown started on %s mode %d (%d humans, %d bots)", smapname, gamemode, bg_humancount(), bg_bots.length());
    }

    // Battleground bot hold (BG cluster, Nov 3): fillbots drop bots onto
    // the RPG map up to ~10s before the changemap, and their FPS bot AI
    // targets/fights immediately. A held bot is a fillbot while no match
    // is running: ai::update skips its think (no targeting, no firing,
    // no movement) until bg_match_active opens the gate at match start.
    // Self-clearing: match start sets bg_match_active, match end and
    // queue cancel/dissolve delete the bots.
    bool bg_bot_held(int cn)
    {
        if(bg_match_active) return false;
        // Nov 18 (.140, Note 224): the hold also released when a BG
        // match is live even if bg_match_active was never set. The flag
        // is only set inside if(bg_match_starting) at map-load time, so
        // a match that started without the queue path (or whose flag was
        // consumed before the load completed) left bg_match_active false
        // while the CTF clock ran, and every bot stayed frozen in WAIT
        // (ai::update skips a held bot's think and stopmoving()s it, so
        // it never paths, even when bumped). A live BG match is the real
        // gate: BG mode + BG map + countdown over + not intermission.
        // Bots only exist on BG maps during a match (deleted on return
        // to rpg_01), so this cannot release them early on the RPG map.
        if(bg_isbgmode(gamemode) && rpg::bgmap(smapname) && !bg_start_active && interm <= 0) return false;
        loopv(bg_bots) if(bg_bots[i] == cn) return true;
        return false;
    }

    // Per-player leave (BG cluster, Nov 3, Ed: the host-leave edge is
    // old-engine only; the match continues for everyone else unless
    // the leaver was the only player). Discard the leaver's pending
    // tally, then ack so the client disconnects itself: a server-side
    // kick would show as "kicked", the ack keeps it voluntary. The
    // match itself is untouched, so everyone else keeps playing and
    // their pending tallies still bank at the scoreboard.
    static void bg_leave(clientinfo *cq)
    {
        if(!cq || !bg_match_active || cq->state.state == CS_SPECTATOR) return;
        // v0.1.47 notes fix 1(b) (Ed's ruling): leaving mid-match puts
        // the player back in front of Lady Abbott, like a finished
        // match. A listen server runs one map at a time, so this only
        // works when the leaver is the LAST human in the match: the
        // match ends and the changemap rides the existing match-end
        // return path (client spawns at Abbott). With other humans
        // still playing, the leaver disconnects to the menu as before
        // (their pending Embers are forfeited either way).
        int humansleft = 0;
        // Server stability (Nov 28): only connected humans keep the
        // match alive; a still-connecting client must not block the
        // last-human match-end path.
        loopv(clients) if(clients[i] && clients[i] != cq && clients[i]->connectionState == CONNECTION_STATE_CONNECTED && clients[i]->state.ai.type == ai::AI_TYPE_NONE && clients[i]->state.state != CS_SPECTATOR) humansleft++;
        bg_pending.erase(cq->name);
        if(bg_isinstance())
        {
            // Battleground instances (Step D): the world server is still
            // running, so a leaver goes home instead of to the menu.
            // Pending Embers are forfeited, as before.
            if(humansleft == 0)
            {
                conoutf("bg: '%s' left the battleground (last human, match ends; pending Embers forfeited)", cq->name);
                bg_redirect_to_world();
                bg_reset_match();
                return;
            }
            if(bg_world_ip[0] && bg_world_port > 0) sendf(cq->clientnum, 1, "risii", N_BG_REDIRECT, bg_world_ip, bg_world_port, 0);
            else sendf(cq->clientnum, 1, "ri", N_BG_LEFT);
            conoutf("bg: '%s' left the battleground (pending Embers forfeited)", cq->name);
            return;
        }
        if(humansleft == 0)
        {
            conoutf("bg: '%s' left the battleground (last human, match ends; pending Embers forfeited)", cq->name);
            changemap("rpg_01", 16);
            return;
        }
        sendf(cq->clientnum, 1, "ri", N_BG_LEFT);
        conoutf("bg: '%s' left the battleground (pending Embers forfeited)", cq->name);
    }

    // --- Battlegrounds: KOTH/TFF capture points (Nov 6) ---
    // Server-authoritative point logic. CTF keeps its flag entities;
    // KOTH/TFF maps carry NO flag/base entities, so points are defined
    // here as code-side coordinates taken from the validated map layouts
    // (not trusted from the task brief — verified against the generator
    // sources: koth-riverbend generate/validate scripts, crater
    // generate_crater_battlefield.js). Coordinates are the point MARKER
    // positions: Riverbend centre (2048,2048) is the island plateau
    // centre (the task brief's 1856,2048 is a lamp, not the point);
    // Raven pit is (2464,2688), the 180-degree mirror of Wolf pit
    // (1632,1408) — the brief's (2368,2720) is a lamp. Crater
    // secondaries are the platform centres at 2208.
    // Presence: alive players within radius horizontally and within
    // +/-48u vertically of the point height (pit rims are +64 above
    // the pit floor and the field is -64 below the island court, so
    // rim/field players cannot capture from outside the point).
    // Capture (NEUTRALIZE-THEN-CAP, Ed Nov 6 11:12): taking an
    // ENEMY-held point is two stages — hold alone for the full capture
    // time to strip it to neutral, then hold alone for another full
    // capture time to own it (enemy point = 2x time, neutral = 1x).
    // One team present alone progresses toward that team; both present
    // = contested (progress holds); as soon as no member of the
    // progressing team remains on the point (died or left), its
    // progress resets to zero immediately — if it was neutralizing,
    // the original owner KEEPS the point (successful defence); if it
    // was capturing a neutral point, the point stays neutral. All
    // parties dead while neutral leaves it neutral. On capture the
    // owner flips and an announcement goes out. KOTH earns hold time
    // per owned point per second; TFF earns points per owned point per
    // 10s. Win targets (Ed, Nov 6): KOTH 4 min accumulated hold time,
    // TFF first to 1000 points or highest at the 10-min timer. KOTH
    // ALL-HELD BONUS (confirmed by Ed, Nov 6 11:13): a team holding
    // ALL live points wins at 3 min accumulated instead of 4.
    // TFF KILL POINTS:
    // +14 to the killer's TEAM on a game-time kill, bots included
    // (bots are team members; human-only would starve bot-heavy
    // matches of kill points) — the +10 Embers rule stays human-only.
    struct bg_pointdef
    {
        const char *name;
        float x, y, z, radius;
        int capms;    // stand time to capture
        int tickpts;  // TFF points per 10s held (0 = KOTH-style hold time)
    };
    static const bg_pointdef bg_koth_points[] =
    {
        { "Island",   1024, 1024, 1168,  96, 10000, 0 },
        { "Farm",      400, 1650, 1160, 128, 10000, 0 },
        { "Quarry",   1650,  400, 1177, 128, 10000, 0 },
        // Bridges are future points 4/5 (Ed, Nov 6): INACTIVE until
        // usage justifies them. Add entries here to activate.
    };
    static const bg_pointdef bg_tff_points[] =
    {
        { "Citadel",   2048, 2048, 2208, 160, 20000, 10 },
        { "Southwest", 1344, 1344, 2208,  96, 12000, 5 },
        { "Southeast", 2752, 1344, 2208,  96, 12000, 5 },
        { "Northeast", 2752, 2752, 2208,  96, 12000, 5 },
        { "Northwest", 1344, 2752, 2208,  96, 12000, 5 },
    };
    static const int BG_KOTH_WIN_MS = 240000;      // 4 minutes hold time
    static const int BG_KOTH_WIN_ALL_MS = 180000;  // 3 minutes while holding all live points (bonus, confirmed by Ed Nov 6 11:13)
    struct bg_pointstate
    {
        int owner;    // 0 neutral, 1 Blue/Wolf, 2 Red/Raven
        int capteam;  // team currently progressing a capture (0 = none)
        int capms;    // progress toward capteam (0..def.capms)
        int earnms;   // TFF: ms of ownership banked toward the next 10s tick
    };
    static bg_pointstate bg_points[8];
    static int bg_npoints = 0;
    static int bg_points_lastms = 0;
    static int bg_points_lastsync = 0;
    static int bg_sync_owner[8], bg_sync_capteam[8], bg_sync_capprog[8], bg_sync_s1 = -1, bg_sync_s2 = -1;

    static const char *bg_teamname(int team) { return team == 1 ? "Wolf" : "Raven"; }

    static const bg_pointdef *bg_pointdefs(int mode, int &n)
    {
        if(mode == BG_MODE_KOTH) { n = sizeof(bg_koth_points)/sizeof(bg_koth_points[0]); return bg_koth_points; }
        if(mode == BG_MODE_TFF) { n = sizeof(bg_tff_points)/sizeof(bg_tff_points[0]); return bg_tff_points; }
        n = 0;
        return NULL;
    }

    // Mode team score for the scoreboard/win comparison: KOTH hold
    // seconds, TFF points. CTF keeps ctfmode.totalscore (callers branch).
    static int bg_point_team_score(int mode, int team)
    {
        if(team < 1 || team > 2) return 0;
        if(mode == BG_MODE_KOTH) return bg_hold_ms[team-1]/1000;
        if(mode == BG_MODE_TFF) return bg_score[team-1];
        return 0;
    }

    static void bg_points_sync(bool force)
    {
        if(!bg_match_active || bg_npoints <= 0) return;
        int n = 0;
        const bg_pointdef *defs = bg_pointdefs(gamemode, n);
        if(!defs) return;
        int s1 = bg_point_team_score(gamemode, 1), s2 = bg_point_team_score(gamemode, 2);
        bool changed = force || s1 != bg_sync_s1 || s2 != bg_sync_s2 || totalmillis - bg_points_lastsync >= 1000;
        loopi(bg_npoints)
        {
            int prog = bg_points[i].capteam ? min(bg_points[i].capms*1000/max(defs[i].capms, 1), 1000) : 0;
            if(!changed && (bg_points[i].owner != bg_sync_owner[i] || bg_points[i].capteam != bg_sync_capteam[i] || prog/50 != bg_sync_capprog[i]/50)) changed = true;
            if(changed)
            {
                sendf(-1, 1, "ri8", N_BG_POINT, gamemode, s1, s2, i, bg_points[i].owner, bg_points[i].capteam, prog);
                bg_sync_owner[i] = bg_points[i].owner;
                bg_sync_capteam[i] = bg_points[i].capteam;
                bg_sync_capprog[i] = prog;
            }
        }
        if(changed) { bg_sync_s1 = s1; bg_sync_s2 = s2; bg_points_lastsync = totalmillis; }
    }

    static void bg_points_reset(int mode, const char *map)
    {
        int n = 0;
        const bg_pointdef *defs = bg_pointdefs(mode, n);
        bg_npoints = defs ? n : 0;
        loopi(8) { bg_points[i].owner = 0; bg_points[i].capteam = 0; bg_points[i].capms = 0; bg_points[i].earnms = 0; }
        bg_hold_ms[0] = bg_hold_ms[1] = 0;
        bg_score[0] = bg_score[1] = 0;
        bg_winner = 0;
        bg_pending_winner = 0;
        bg_points_lastms = totalmillis;
        bg_sync_s1 = bg_sync_s2 = -1;
        loopi(8) { bg_sync_owner[i] = bg_sync_capteam[i] = bg_sync_capprog[i] = -1; }
        if(defs) conoutf("bg: points reset for mode %d on %s (%d points)", mode, map ? map : "?", bg_npoints);
        bg_points_sync(true);
    }

    static bool bg_holdsall(int team)
    {
        if(bg_npoints <= 0 || team < 1 || team > 2) return false;
        loopi(bg_npoints) if(bg_points[i].owner != team) return false;
        return true;
    }

    static void bg_win(int team)
    {
        if(!bg_match_active || interm > 0 || team < 1 || team > 2) return;
        bg_winner = team;
        if(gamemode == BG_MODE_KOTH) sendservmsgf("%s team holds Riverbend!", bg_teamname(team));
        else if(gamemode == BG_MODE_TFF) sendservmsgf("%s team wins Crater Battlefield!", bg_teamname(team));
        else sendservmsgf("%s team wins the battleground!", bg_teamname(team));
        conoutf("bg: %s team wins mode %d (KOTH hold %ds/%ds, TFF %d/%d)", bg_teamname(team), gamemode, bg_hold_ms[0]/1000, bg_hold_ms[1]/1000, bg_score[0], bg_score[1]);
        startintermission();
    }

    static void bg_points_tick()
    {
        if(!bg_match_active || bg_npoints <= 0) return;
        // Countdown freeze (Dec 28, Scout 752172e + a153061 Riverbend):
        // bots spawn on/near Farm and Quarry and accrued capture
        // progress before the match started (Farm 60 / Quarry 65 on
        // the chips at "MATCH STARTS IN 3"), which then wiped when
        // they moved off after start. The a153061 freeze gated only
        // bg_start_active, but the accrual window is earlier: the
        // in-place join activates the match (bg_match_active, bots
        // filled on the points) while the human is still loading,
        // and bg_start_countdown only runs once everyone has loaded
        // (a153061 server log: activate 15:39:05, countdown
        // 15:39:10 — 5s of accrual, replayed to the loading client
        // as queued syncs during the countdown display). Freeze for
        // the whole starting phase too; keep lastms fresh so the
        // first live tick does not fast-forward a frozen-sized dt.
        if(bg_start_active || bg_match_starting) { bg_points_lastms = totalmillis; return; }
        int n = 0;
        const bg_pointdef *defs = bg_pointdefs(gamemode, n);
        if(!defs || n != bg_npoints) return;
        int dt = totalmillis - bg_points_lastms;
        bg_points_lastms = totalmillis;
        if(dt <= 0) return;
        if(dt > 500) dt = 500; // hitch clamp: captures run slow, never fast-forward
        // DEFERRED WIN (v0.1.68 fix): a TFF kill that reached the win target set
        // bg_pending_winner in dodamage(). Fire it here, on the next tick, after
        // dodamage() has returned. The rest of this tick is harmless (the win
        // checks below no-op once interm > 0, and the sync sends the final state).
        if(bg_pending_winner)
        {
            int w = bg_pending_winner;
            bg_pending_winner = 0;
            bg_win(w);
        }
        loopi(bg_npoints)
        {
            const bg_pointdef &def = defs[i];
            bg_pointstate &pt = bg_points[i];
            int present[3] = { 0, 0, 0 };
            clientinfo *presenters[64]; int npresenters = 0;
            loopvj(clients)
            {
                clientinfo *ci = clients[j];
                if(!ci || ci->state.state != CS_ALIVE) continue;
                int team = ctfteamflag(ci->team);
                if(team < 1 || team > 2) continue;
                vec delta(ci->state.o.x - def.x, ci->state.o.y - def.y, ci->state.o.z - def.z);
                if(delta.x*delta.x + delta.y*delta.y > def.radius*def.radius) continue;
                if(delta.z < -48 || delta.z > 48) continue;
                present[team]++;
                if(npresenters < 64) presenters[npresenters++] = ci;
            }
            if(present[1] > 0 && present[2] == 0)
            {
                if(pt.capteam != 1) { pt.capteam = 1; pt.capms = 0; }
                if(pt.owner != 1)
                {
                    pt.capms += dt;
                    if(pt.capms >= def.capms)
                    {
                        if(pt.owner == 0)
                        {
                            pt.owner = 1; pt.capteam = 0; pt.capms = 0; pt.earnms = 0;
                            for(int q = 0; q < npresenters; q++) if(ctfteamflag(presenters[q]->team) == 1) presenters[q]->state.objectives++;
                            sendservmsgf("Wolf captures the %s!", def.name);
                            conoutf("bg: Wolf captures %s (mode %d)", def.name, gamemode);
                        }
                        else
                        {
                            // NEUTRALIZE-THEN-CAP stage 1 (Ed, Nov 6
                            // 11:12): Wolf stripped Raven's point to
                            // neutral. Wolf must now hold it alone for
                            // another full capture time to own it, and
                            // Raven can retake it while it stands
                            // neutral. The point earns for nobody
                            // while neutral.
                            pt.owner = 0; pt.capteam = 0; pt.capms = 0; pt.earnms = 0;
                            sendservmsgf("Wolf neutralizes the %s!", def.name);
                            conoutf("bg: Wolf neutralizes %s (mode %d)", def.name, gamemode);
                        }
                    }
                }
                else { pt.capteam = 0; pt.capms = 0; }
            }
            else if(present[2] > 0 && present[1] == 0)
            {
                if(pt.capteam != 2) { pt.capteam = 2; pt.capms = 0; }
                if(pt.owner != 2)
                {
                    pt.capms += dt;
                    if(pt.capms >= def.capms)
                    {
                        if(pt.owner == 0)
                        {
                            pt.owner = 2; pt.capteam = 0; pt.capms = 0; pt.earnms = 0;
                            for(int q = 0; q < npresenters; q++) if(ctfteamflag(presenters[q]->team) == 2) presenters[q]->state.objectives++;
                            sendservmsgf("Raven captures the %s!", def.name);
                            conoutf("bg: Raven captures %s (mode %d)", def.name, gamemode);
                        }
                        else
                        {
                            // NEUTRALIZE-THEN-CAP stage 1 (Ed, Nov 6
                            // 11:12): Raven stripped Wolf's point to
                            // neutral. Raven must now hold it alone for
                            // another full capture time to own it, and
                            // Wolf can retake it while it stands
                            // neutral. The point earns for nobody
                            // while neutral.
                            pt.owner = 0; pt.capteam = 0; pt.capms = 0; pt.earnms = 0;
                            sendservmsgf("Raven neutralizes the %s!", def.name);
                            conoutf("bg: Raven neutralizes %s (mode %d)", def.name, gamemode);
                        }
                    }
                }
                else { pt.capteam = 0; pt.capms = 0; }
            }
            else if(present[1] > 0 && present[2] > 0)
            {
                // contested: progress holds, nobody earns
            }
            else
            {
                // Wipe-reset (Ed, Nov 6): the team that was capturing
                // or neutralizing has nobody left on the point (all
                // died or walked off), so its progress resets to zero
                // IMMEDIATELY instead of decaying gradually. If the
                // point was neutral it stays neutral and earns for
                // nobody; if it was owned by the other team, that team
                // KEEPS ownership (a successful defence) and keeps
                // earning. Only progress is wiped, never ownership.
                if(pt.capteam != 0)
                {
                    conoutf("bg: capture of %s by %s wiped, progress reset (mode %d)", def.name, bg_teamname(pt.capteam), gamemode);
                    pt.capms = 0; pt.capteam = 0;
                }
            }
            // Hold earnings: each owned point earns for its owner.
            if(pt.owner >= 1 && pt.owner <= 2)
            {
                if(gamemode == BG_MODE_KOTH) bg_hold_ms[pt.owner-1] += dt;
                else if(gamemode == BG_MODE_TFF)
                {
                    pt.earnms += dt;
                    if(pt.earnms >= 10000)
                    {
                        pt.earnms -= 10000;
                        bg_score[pt.owner-1] += def.tickpts;
                        conoutf("bg: %s earns +%d from %s (TFF %d/%d)", bg_teamname(pt.owner), def.tickpts, def.name, bg_score[0], bg_score[1]);
                    }
                }
            }
        }
        // Win checks.
        if(gamemode == BG_MODE_KOTH)
        {
            loopk(2)
            {
                int team = k+1;
                int target = bg_holdsall(team) ? BG_KOTH_WIN_ALL_MS : BG_KOTH_WIN_MS;
                if(bg_hold_ms[k] >= target) { bg_win(team); break; }
            }
        }
        else if(gamemode == BG_MODE_TFF)
        {
            loopk(2) if(bg_score[k] >= BG_TFF_WIN_POINTS) { bg_win(k+1); break; }
        }
        bg_points_sync();
    }

    // Load balancing (Dec 13, 2026): queue helpers. One queue per
    // forming group: same-mode joiners share the oldest forming queue
    // with room; a full queue closes early and overflow forms a new
    // queue; a different mode always forms its own queue. Each queue
    // reserves a pool instance on formation (bg_tick drives the Lua
    // reservation channel) so the instance loads the mode/map during
    // the countdown.
    static int bg_queue_capacity() { return bg_bot_teamsize*2; }
    static bg_queue *bg_find_queue(int clientnum)
    {
        loopv(bg_queues) loopvj(bg_queues[i]->members)
            if(bg_queues[i]->members[j] == clientnum) return bg_queues[i];
        return NULL;
    }
    static void bg_queue_send_overlay(bg_queue *q, clientinfo *ci)
    {
        int secs = q->waiting ? 15 : (q->until - totalmillis + 999) / 1000;
        if(secs < 1) secs = 1;
        sendf(ci->clientnum, 1, "ri3", N_BG_QUEUE, q->mode, secs);
    }
    // Dissolve a queue without a match: hand its reserved instance
    // back to the pool (Lua POSTs status=idle; the instance disarms).
    static void bg_queue_dissolve(bg_queue *q, bool notify)
    {
        if(q->reserve_id > 0) bg_release_pending.add(q->reserve_id);
        if(bg_reserve_for == q) bg_reserve_for = NULL; // in-flight answer releases itself in bg_tick
        loopv(q->members)
        {
            clientinfo *ci = getinfo(q->members[i]);
            if(!ci || ci->connectionState != CONNECTION_STATE_CONNECTED) continue;
            sendf(ci->clientnum, 1, "ri3", N_BG_QUEUE, 0, 0);
            if(notify) sendf(ci->clientnum, 1, "ris", N_SERVMSG, "No battleground instance is available right now. Please try again in a moment.");
        }
        bg_queues.removeobj(q);
        delete q;
    }
    // Redirect every member to the queue's reserved instance and drop
    // the queue. Names are checked at redirect time so a reused
    // clientnum cannot redirect the wrong player (the member list was
    // pruned to live clients in bg_tick; a name is required).
    static void bg_queue_redirect(bg_queue *q)
    {
        loopv(q->members)
        {
            clientinfo *ci = getinfo(q->members[i]);
            if(!ci || !ci->name[0] || ci->connectionState != CONNECTION_STATE_CONNECTED) continue;
            sendf(ci->clientnum, 1, "risii", N_BG_REDIRECT, q->reserve_ip.c_str(), q->reserve_port, q->reserve_id);
            conoutf("bg: redirecting '%s' to instance %d (%s:%d)", ci->name, q->reserve_id, q->reserve_ip.c_str(), q->reserve_port);
        }
        if(bg_reserve_for == q) bg_reserve_for = NULL;
        bg_queues.removeobj(q);
        delete q;
    }

    static bool bg_queue_join(clientinfo *cq, const char *modestr)
    {
        if(!cq) return false;
        // Queue mode rides in the dialogue action ("ctf"/"koth"/"tff").
        // Anything else is refused with a SERVMSG, same as before.
        int mode = 0;
        if(!strcmp(modestr, "ctf")) mode = BG_MODE_CTF;
        else if(!strcmp(modestr, "koth")) mode = BG_MODE_KOTH;
        else if(!strcmp(modestr, "tff")) mode = BG_MODE_TFF;
        if(!mode)
        {
            sendf(cq->clientnum, 1, "ris", N_SERVMSG, "That battleground is not ready yet.");
            return false;
        }
        if(bg_match_active)
        {
            sendf(cq->clientnum, 1, "ris", N_SERVMSG, "A battleground is already in progress. Talk to Lady Abbott when it ends.");
            return false;
        }
        bg_queue *q = bg_find_queue(cq->clientnum);
        if(q) { bg_queue_send_overlay(q, cq); return true; } // already queued (any mode)
        // Oldest forming queue for this mode with room wins; a waiting
        // queue (countdown over) takes no new members, and a full
        // queue overflows into a new one on another instance.
        loopv(bg_queues)
            if(bg_queues[i]->mode == mode && !bg_queues[i]->waiting &&
               bg_queues[i]->members.length() < bg_queue_capacity()) { q = bg_queues[i]; break; }
        if(!q)
        {
            q = new bg_queue(mode, totalmillis + 45000);
            bg_queues.add(q);
            conoutf("bg: queue formed for mode %d (reserving an instance)", mode);
        }
        q->members.add(cq->clientnum);
        if(q->members.length() >= bg_queue_capacity() && q->until > totalmillis + 10000)
        {
            // Full: no reason to wait out the gather countdown. Close
            // in 10s (reservation + travel headroom); the next joiner
            // of this mode forms a new queue on another instance.
            q->until = totalmillis + 10000;
            loopv(q->members)
            {
                clientinfo *ci = getinfo(q->members[i]);
                if(ci && ci->connectionState == CONNECTION_STATE_CONNECTED) bg_queue_send_overlay(q, ci);
            }
            conoutf("bg: queue for mode %d is full (%d), closing in 10s", mode, q->members.length());
        }
        bg_queue_send_overlay(q, cq);
        sendf(cq->clientnum, 1, "ris", N_SERVMSG, "You joined the battleground queue.");
        return true;
    }

    // Test-only hook (Step D, Dec 8): join a named client to the BG queue
    // from Lua. The live test cannot drive Lady Abbott's dialogue from a
    // scripted client (rpgrespond requires a hardware event, and addmsg
    // is not scriptable), so the test-only bgtest module calls this.
    // Returns 1 if the client was queued, 0 if not found / refused.
    // NOT a gameplay path: production clients can only join via Abbott.
    // Server build only (EXPORT does not exist on the client build).
#ifndef CLIENT
    EXPORT(int bg_test_queue_join(const char *name, const char *modestr))
    {
        loopv(clients)
        {
            clientinfo *ci = clients[i];
            if(ci && ci->connectionState == CONNECTION_STATE_CONNECTED && ci->state.ai.type == ai::AI_TYPE_NONE && !strcmp(ci->name, name))
                return bg_queue_join(ci, modestr) ? 1 : 0;
        }
        return 0;
    }

    // Test-only hook (Step D, Dec 8): leave the BG match for a named
    // client from Lua. Lets the live test prove the instance -> world
    // return redirect (N_BG_REDIRECT) without waiting out a full
    // 10-minute match. Returns 1 if the client was found and left,
    // 0 if not found / not in a match. NOT a gameplay path:
    // production clients leave via the in-game leave button.
    // Server build only (EXPORT does not exist on the client build).
    EXPORT(int bg_test_leave(const char *name))
    {
        loopv(clients)
        {
            clientinfo *ci = clients[i];
            if(ci && ci->connectionState == CONNECTION_STATE_CONNECTED && ci->state.ai.type == ai::AI_TYPE_NONE && !strcmp(ci->name, name))
            {
                if(!bg_match_active) return 0;
                bg_leave(ci);
                return 1;
            }
        }
        return 0;
    }
#endif

#ifndef CLIENT
    // Step E (Dec 8): match results for the master. The instance Lua
    // polls bg_results_json() after a match ends; when it is non-empty
    // it POSTs the result to the master and calls bg_results_clear().
    // The world Lua polls the master for pending results and banks
    // each player's Embers with bg_bank_embers(). Server build only.
    static std::string bg_results_jsonbuf;
    static void bg_json_escape(std::string &out, const char *s)
    {
        for(const char *p = s; *p; p++)
        {
            if(*p == '"' || *p == '\\') { out += '\\'; out += *p; }
            else if((unsigned char)*p < 0x20) { defformatstring(esc)("\\u%04x", (unsigned char)*p); out += esc; }
            else out += *p;
        }
    }

    EXPORT(const char *bg_results_json())
    {
        if(!bg_match_results_ready) return "";
        const char *bgtype = gamemode == BG_MODE_CTF ? "ctf"
                           : gamemode == BG_MODE_KOTH ? "koth"
                           : gamemode == BG_MODE_TFF ? "tff" : "";
        bg_results_jsonbuf.clear();
        defformatstring(head)("{\"winner\":%d,\"score1\":%d,\"score2\":%d,\"ended_at\":%d,\"map\":\"%s\",\"bg_type\":\"%s\",\"players\":[",
            bg_match_winner, bg_match_score1, bg_match_score2, bg_match_ended_at, smapname, bgtype);
        bg_results_jsonbuf += head;
        loopv(bg_match_results)
        {
            bg_result_player &rp = bg_match_results[i];
            if(i) bg_results_jsonbuf += ',';
            std::string escname;
            bg_json_escape(escname, rp.name);
            defformatstring(pj)("{\"name\":\"%s\",\"team\":%d,\"embers\":%d,\"won\":%s}",
                escname.c_str(), rp.team, rp.embers, rp.won ? "true" : "false");
            bg_results_jsonbuf += pj;
        }
        bg_results_jsonbuf += "]}";
        return bg_results_jsonbuf.c_str();
    }

    EXPORT(void bg_results_clear())
    {
        bg_match_results.shrink(0);
        bg_match_winner = 0;
        bg_match_score1 = 0;
        bg_match_score2 = 0;
        bg_match_ended_at = 0;
        bg_match_results_ready = false;
    }

    // Step E (Dec 8): world-side Embers banking for a match result.
    // Banks `amount` Embers into the WORLD's authoritative rpg.db
    // (rpg::addembers) and, when the player is currently connected,
    // sends the new total (N_RPG_EMBERS) plus a System-tab line.
    // Returns the new total, or -1 when the character row is missing.
    // Only the world may call this: an instance must report to the
    // master instead of banking locally.
    EXPORT(int bg_bank_embers(const char *name, int amount))
    {
        if(!name || !name[0] || amount < 0) return -1;
        if(bg_isinstance()) return -1;
        int newtotal = rpg::addembers(name, amount);
        if(newtotal < 0) return -1;
        loopv(clients)
        {
            clientinfo *ci = clients[i];
            if(ci && ci->state.ai.type == ai::AI_TYPE_NONE && !strcmp(ci->name, name))
            {
                sendf(ci->clientnum, 1, "ri2", N_RPG_EMBERS, newtotal);
                defformatstring(bankmsg)("+%d Embers banked.", amount);
                rpg_qmsg(ci, bankmsg);
                break;
            }
        }
        conoutf("rpg: battleground result bank: +%d Embers to '%s' (total %d)", amount, name, newtotal);
        return newtotal;
    }
#endif

    // Leave the queue (N_BG_CANCEL, v0.1.41). Removes the member and
    // acks with N_BG_QUEUE 0,0 so the client clears its overlay; the
    // ack is sent even if the client was not in the list, so a
    // client/server disagreement still clears. If the queue empties,
    // dissolve immediately and release its reserved instance. If the
    // queue is already gone (cancel raced the redirect), ignore: the
    // client is in the match, and
    // leaving a match is separate work. Queue join changes no RPG
    // state (no teleport, no flag), so cancel needs no
    // position/inventory restore.
    static void bg_queue_cancel(clientinfo *cq)
    {
        if(!cq) return;
        bg_queue *q = bg_find_queue(cq->clientnum);
        if(!q) return;
        loopvrev(q->members) if(q->members[i] == cq->clientnum) q->members.remove(i);
        sendf(cq->clientnum, 1, "ri3", N_BG_QUEUE, 0, 0);
        if(q->members.empty()) bg_queue_dissolve(q, false);
    }

    static void bg_tick()
    {
        // Load balancing (Dec 13, 2026): drive every queue. Prune dead
        // members, dissolve empty queues (releasing their instance),
        // close queues at countdown end, redirect queues that hold a
        // reservation, and keep retrying reservations for the rest.
        loopvrev(bg_queues)
        {
            bg_queue *q = bg_queues[i];
            for(int j = q->members.length()-1; j >= 0; j--) if(!bg_clientlive(q->members[j])) q->members.remove(j);
            if(q->members.empty()) { bg_queue_dissolve(q, false); continue; }
            if(!q->waiting && totalmillis >= q->until)
            {
                q->waiting = true;
                q->wait_until = totalmillis + 300000; // wait up to 5 min for an instance to free up
                q->overlay_refresh = 0;
                conoutf("bg: queue for mode %d closed with %d member(s)%s", q->mode,
                        q->members.length(), q->reserve_id > 0 ? ", instance reserved" : ", waiting for an instance");
            }
            if(q->waiting && q->reserve_id > 0) { bg_queue_redirect(q); continue; }
            if(q->waiting && totalmillis >= q->wait_until)
            {
                conoutf("bg: queue for mode %d dissolved, no instance freed up in 5 minutes", q->mode);
                bg_queue_dissolve(q, true);
                continue;
            }
            if(q->waiting && totalmillis >= q->overlay_refresh)
            {
                q->overlay_refresh = totalmillis + 10000;
                loopvj(q->members)
                {
                    clientinfo *ci = getinfo(q->members[j]);
                    if(!ci || ci->connectionState != CONNECTION_STATE_CONNECTED) continue;
                    bg_queue_send_overlay(q, ci);
                    if(!q->wait_notified)
                        sendf(ci->clientnum, 1, "ris", N_SERVMSG, "All battleground instances are busy. Waiting for one to free up...");
                }
                q->wait_notified = true;
            }
        }
        // Reservation channel: one request in flight. Answer first,
        // then raise the next queue that needs an instance (waiting
        // queues before forming ones, oldest first within each).
        if(bg_reserve_state)
        {
            if(bg_reserve_go)
            {
                if(bg_reserve_for && bg_queues.find(bg_reserve_for) >= 0 && bg_reserve_for->reserve_id == 0)
                {
                    bg_reserve_for->reserve_id = bg_reserve_id;
                    bg_reserve_for->reserve_ip = bg_reserve_ip;
                    bg_reserve_for->reserve_port = bg_reserve_port;
                    conoutf("bg: queue mode %d reserved instance %d (%s:%d)", bg_reserve_for->mode,
                            bg_reserve_id, (const char *)bg_reserve_ip, bg_reserve_port);
                    if(bg_reserve_for->waiting) bg_queue_redirect(bg_reserve_for);
                }
                else if(bg_reserve_id > 0) bg_release_pending.add(bg_reserve_id); // queue dissolved meanwhile
                bg_reserve_for = NULL;
                bg_reserve_state = 0;
                bg_reserve_go = 0;
            }
            else if(bg_reserve_failed || totalmillis >= bg_reserve_until)
            {
                if(bg_reserve_for && bg_queues.find(bg_reserve_for) >= 0)
                    bg_reserve_for->reserve_retry = totalmillis + 10000; // an instance may free up; keep trying
                bg_reserve_for = NULL;
                bg_reserve_state = 0;
                bg_reserve_failed = 0;
            }
        }
        if(!bg_reserve_state)
        {
            bg_queue *next = NULL;
            loopv(bg_queues)
            {
                bg_queue *q = bg_queues[i];
                if(q->reserve_id > 0 || totalmillis < q->reserve_retry) continue;
                if(!next || (q->waiting && !next->waiting)) next = q;
            }
            if(next)
            {
                bg_reserve_for = next;
                bg_reserve_state = next->mode;
                bg_reserve_until = totalmillis + 15000;
            }
        }
        // Release channel: hand dissolved queues' instances back, one
        // at a time; Lua clears bg_release_id after the POST. A 15s
        // silence drops the release (the instance's arm expiry is the
        // backstop that returns it to idle).
        if(bg_release_id)
        {
            if(totalmillis >= bg_release_until) bg_release_id = 0;
        }
        else if(!bg_release_pending.empty())
        {
            bg_release_id = bg_release_pending[0];
            bg_release_pending.remove(0);
            bg_release_until = totalmillis + 15000;
        }
        // Battleground instances (Step D): instance match start. The
        // instance arms when its Lua module sees the master list it as
        // queueing, and preloads/resets the assigned map/mode while
        // empty (below). Join flow (Ed, Dec 28 .224): the redirected
        // player must load INTO the countdown with the bots already
        // there -- no alone period on the map, then a refresh
        // (changemap) that respawns everyone before the counter. So
        // when the first human connects to an instance already on the
        // assigned map, the match activates in place at once: bots
        // fill while that human is still loading (their INITAI/spawn
        // messages queue ahead of the countdown on the reliable
        // channel), the game pauses, and the 10s countdown starts as
        // soon as every connected human has loaded. Late queue
        // members load into the same paused countdown (finishConnect
        // sends them the remaining seconds + point state) and
        // bg_trimexcessbots keeps the roster at capacity. Only when
        // the assigned map is NOT loaded yet (retype race: a human
        // beat the preload) does the old changemap path run, and it
        // runs immediately instead of after a 15s alone grace. No
        // humans within 240s of arming = an expired assignment (the
        // reservation is made when the queue forms, so the arm must
        // outlive the 45s countdown plus redirect travel; a dissolved
        // queue releases explicitly).
        if(bg_isinstance() && bg_redirect_armed)
        {
            if(!bg_redirect_arm_time) { bg_redirect_arm_time = totalmillis; bg_assign_loaded = false; }
            int humans = bg_humancount();
            bool assigned = bg_isbgmode(bg_assign_mode) && bg_assign_map[0];
            bool onassigned = assigned && bg_assign_mode == gamemode && !strcmp(bg_assign_map, smapname);
            // Preload/reset the assigned mode/map while the queue
            // countdown runs and nobody is connected. This runs once
            // per arm even when the instance is already on the
            // assigned map: the empty changemap is what clears the
            // previous match's flag/item/score state, which the
            // in-place start below deliberately does not redo in front
            // of a loading player. Arriving players are never bounced
            // through it (humans > 0 skips it).
            if(!bg_assign_loaded && humans <= 0 && assigned)
            {
                bg_assign_loaded = true;
                conoutf("bg: loading assigned battleground %s mode %d", (const char *)bg_assign_map, bg_assign_mode);
                changemap(bg_assign_map, bg_assign_mode);
            }
            if(humans <= 0)
            {
                if(!bg_match_active) bg_redirect_first_seen = 0;
                if(totalmillis >= bg_redirect_arm_time + 240000)
                {
                    bg_redirect_armed = 0;
                    bg_redirect_arm_time = 0;
                    bg_redirect_first_seen = 0;
                    bg_assign_mode = 0;
                    DELETEA(bg_assign_map); bg_assign_map = newstring("");
                    conoutf("bg: redirect assignment expired, no players arrived");
                }
            }
            else if(onassigned && bg_assign_loaded)
            {
                if(!bg_redirect_first_seen) bg_redirect_first_seen = totalmillis;
                if(!bg_match_active)
                {
                    bg_match_starting = true; // Lua: starting, not expired
                    bg_botfilled = false; // fresh fill for this match
                    conoutf("bg: starting match in place on %s (%d players arrived, no reload)", smapname, humans);
                    bg_activate_match(); // bots fill while the human loads
                    pausegame(true); // hold everyone until the countdown
                }
                bool allloaded = true;
                loopv(clients) if(clients[i] && clients[i]->connectionState == CONNECTION_STATE_CONNECTED && clients[i]->state.ai.type == ai::AI_TYPE_NONE && clients[i]->state.state != CS_SPECTATOR && !clients[i]->maploaded) allloaded = false;
                // 60s backstop: a stuck load must not hold the match
                // (and the filled bots) forever; that player loads
                // into the running match when their load finishes.
                if(bg_match_starting && (allloaded || totalmillis >= bg_redirect_first_seen + 60000))
                {
                    bg_redirect_armed = 0;
                    bg_redirect_arm_time = 0;
                    bg_redirect_first_seen = 0;
                    bg_match_starting = false;
                    bg_assign_mode = 0;
                    DELETEA(bg_assign_map); bg_assign_map = newstring("");
                    bg_start_countdown();
                }
            }
            else
            {
                // Assigned map not loaded yet: changemap now (no alone
                // grace). waitingForMapLoad completion fills the bots
                // and starts the countdown, as before.
                bg_redirect_armed = 0;
                bg_redirect_arm_time = 0;
                bg_redirect_first_seen = 0;
                bg_match_starting = true;
                bg_botfilled = false;
                conoutf("bg: starting match on instance (%d players arrived, assigned map not preloaded)", humans);
                if(assigned) changemap(bg_assign_map, bg_assign_mode);
                else changemap(smapname, gamemode);
                bg_assign_mode = 0;
                DELETEA(bg_assign_map); bg_assign_map = newstring("");
            }
        }
        else if(bg_isinstance())
        {
            // Disarmed from outside (queue dissolved -> Lua released
            // the instance): forget the arm clock so the next
            // assignment starts a fresh expiry window.
            bg_redirect_arm_time = 0;
            bg_redirect_first_seen = 0;
        }
        // Late joiners after the fill: keep the roster at capacity.
        if(bg_isinstance() && bg_match_active) bg_trimexcessbots();
        if(bg_start_active && totalmillis >= bg_start_until)
        {
            bg_start_active = false;
            pausegame(false);
            if(m_timed && smapname[0]) sendf(-1, 1, "ri2", N_TIMEUP, max((gamelimit - gamemillis)/1000, 1));
            conoutf("bg: match started on %s mode %d", smapname, gamemode);
        }
        // KOTH/TFF points tick only while a match is live: same gate
        // as the kill reward and bot casting (game time only — not the
        // 10s start countdown, not the 30s scoreboard window).
        if(bg_match_active && !bg_start_active && !bg_match_starting && interm <= 0 && (m_koth || m_tff)) bg_points_tick();
        if(bg_match_active && (m_ctf || m_koth || m_tff)) bg_stats_sync();
    }

    // --- dialogue sessions ---
    struct rpg_talksession
    {
        int clientnum;      // -1 = free slot
        int npcid;
        int nodeidx;        // node index in the npc's graph
        std::vector<int> sentresp; // resp indices (into the node) shown as buttons
    };
    static const int MAXTALKSESSIONS = 32;
    static rpg_talksession rpg_talks[MAXTALKSESSIONS];
    static bool rpg_talksinit_done = false;
    static void rpg_talksinit()
    {
        if(rpg_talksinit_done) return;
        rpg_talksinit_done = true;
        loopi(MAXTALKSESSIONS) rpg_talks[i].clientnum = -1;
    }
    static rpg_talksession *rpg_findtalk(int clientnum)
    {
        rpg_talksinit();
        loopi(MAXTALKSESSIONS) if(rpg_talks[i].clientnum == clientnum) return &rpg_talks[i];
        return NULL;
    }
    static void rpg_closetalk(clientinfo *cq)
    {
        if(!cq) return;
        rpg_talksession *t = rpg_findtalk(cq->clientnum);
        if(t) t->clientnum = -1;
        // nodeid -1 = close the panel
        packetbuf p(MAXTRANS, ENET_PACKET_FLAG_RELIABLE);
        putint(p, N_RPG_DIALOG); putint(p, -1);
        sendstring("", p); sendstring("", p); putint(p, 0);
        sendpacket(cq->clientnum, 1, p.finalize());
    }

    // Send one dialogue node to the client (filters responses by condition).
    static void rpg_senddialog(clientinfo *cq, const rpg::dlggraph *g, int nodeidx, int npcid)
    {
        // Dec 15 board crash: this function segfaulted on the second
        // board talk with two players online. Every count/string it
        // walks is now bounds-checked before use, and a talker whose
        // character has not finished loading (empty name) is refused
        // instead of running condition/DB lookups for nobody.
        if(!cq || !g || !cq->name[0]) return;
        if(nodeidx < 0 || nodeidx >= (int)g->nodes.size()) return;
        rpg_talksinit();
        rpg_talksession *t = rpg_findtalk(cq->clientnum);
        if(!t)
        {
            loopi(MAXTALKSESSIONS) if(rpg_talks[i].clientnum < 0) { t = &rpg_talks[i]; break; }
            if(!t) return; // no session slot
            t->clientnum = cq->clientnum;
        }
        const rpg::dlgnode &nd = g->nodes[nodeidx];
        t->npcid = npcid;
        t->nodeidx = nodeidx;
        t->sentresp.clear();
        // Bounded copies: never trust a fixed array to be terminated.
        char graphname[64], nodeid[64];
        copystring(graphname, g->name, sizeof(graphname));
        copystring(nodeid, nd.id, sizeof(nodeid));
        diaglog("rpg: dlgdiag: senddialog graph '%s' node %d '%s' npcid %d player '%s'",
                graphname, nodeidx, nodeid, npcid, cq->name);
        // join say lines with $var substitution (dynamic: no say cap;
        // text grows with the node instead of truncating at 1024)
        std::string text;
        loopi((int)nd.say.size())
        {
            char sub[512];
            rpg::questtextsubst(cq->name, nd.quest, nd.say[i].c_str(), sub, sizeof(sub));
            if(i > 0) text += "\n";
            text += sub;
        }
        diaglog("rpg: dlgdiag: senddialog node '%s' text '%s'", nodeid, text.c_str());
        // response buttons: only those whose conditions all hold.
        // Dec 29 (Ed: no quest limit): ALL of them ship. The wire went
        // variable-length (protocol 291): nodeid, npcname, text, nresp,
        // then nresp strings - the old fixed 4-response format silently
        // dropped every button past the fourth.
        std::vector<std::string> rs;
        loopi((int)nd.resp.size())
        {
            const rpg::dlgresponse &r = nd.resp[i];
            bool ok = true;
            loopj((int)r.cond.size()) if(!rpg::dlgcondmet(cq->name, r.cond[j])) { ok = false; break; }
            if(!ok) continue;
            t->sentresp.push_back(i);
            rs.push_back(std::string(r.text));
        }
        const rpg::npcdef *npc = rpg::npcat(npcid);
        char npcname[64]; npcname[0] = '\0';
        if(npc) copystring(npcname, npc->name, sizeof(npcname));
        packetbuf p(MAXTRANS, ENET_PACKET_FLAG_RELIABLE);
        putint(p, N_RPG_DIALOG); putint(p, nodeidx);
        sendstring(npcname, p); sendstring(text.c_str(), p);
        putint(p, (int)rs.size());
        loopi((int)rs.size()) sendstring(rs[i].c_str(), p);
        sendpacket(cq->clientnum, 1, p.finalize());
    }

    // Execute one dialogue action server-side. xp_granted accumulates givexp
    // for the turn-in summary. Returns false when validation fails (the
    // response is aborted and the session closed).
    static bool rpg_doaction(clientinfo *cq, const rpg::dlgaction &a, int &xp_granted)
    {
        const char *name = cq->name;
        switch(a.verb)
        {
            case rpg::ACT_SETSTAGE:
            {
                const rpg::questdef *qd = rpg::questdefbyid(a.qid);
                int oldst = rpg::queststate(name, a.qid);
                rpg::questsetstage(name, a.qid, a.n);
                if(qd && oldst == 0 && a.n > 0 && a.n < qd->finalstage)
                { defformatstring(m)("Quest accepted: %s", qd->name); rpg_qtoast(cq, true, m); }
                return true;
            }
            case rpg::ACT_COMPLETEQUEST:
            {
                const rpg::questdef *qd = rpg::questdefbyid(a.qid);
                if(!qd) return false;
                int st = rpg::queststate(name, a.qid);
                if(st <= 0 || st == qd->finalstage) return false; // no double turn-in
                // Objective readiness was validated in rpg_respond's
                // preflight BEFORE any action mutated state. Do not
                // re-validate here: collect turn-ins take the items
                // first, so objready is false by design at this point
                // (Dec 29 audit proof: Stock for the Forge consumed
                // items/XP then failed completequest).
                rpg::questsetstage(name, a.qid, qd->finalstage);
                // Money-only quests grant 0 XP: omit the XP tail rather
                // than printing a misleading "(+0 XP)". All existing
                // turn-ins grant XP, so their messages are unchanged.
                defformatstring(done)("Quest complete: %s", qd->name);
                if(xp_granted > 0) formatstring(done)("Quest complete: %s (+%d XP)", qd->name, xp_granted);
                rpg_qtoast(cq, true, done);
                rpg::events::emit(rpg::events::EV_QUEST_COMPLETED, name, qd->name, a.qid, xp_granted);
                return true;
            }
            case rpg::ACT_GIVEITEM:
            {
                if(!rpg::additem(name, a.item, a.count)) return false;
                int iid = rpg::finditem(a.item);
                defformatstring(it)("%s", "");
                if(a.count > 1) formatstring(it)("Received: %dx %s", a.count, rpg::itemname(iid));
                else formatstring(it)("Received: %s", rpg::itemname(iid));
                rpg_qmsg(cq, it);
                return true;
            }
            case rpg::ACT_TAKEITEM:
            {
                char item[64];
                copystring(item, a.item, sizeof(item));
                if(!strcmp(item, "rolled"))
                {
                    int amount = 0;
                    if(!rpg::repeatableget(name, a.qid, item, sizeof(item), &amount)) return false;
                }
                if(rpg::itemcount(name, item) < a.count) return false;
                rpg::removeitem(name, item, a.count);
                return true;
            }
            case rpg::ACT_GIVEXP:
            {
                bool leveled = false;
                int newlevel = rpg::awardxp(name, a.n, &leveled);
                if(newlevel < 0) return false;
                xp_granted += a.n;
                if(leveled) rpg_levelupfx(cq, newlevel);
                return true;
            }
            case rpg::ACT_GIVEMONEY:
            {
                // v0.1.35: money quest rewards (Corvin's necklace quest:
                // givemoney 100 = 1 silver; money is stored as total
                // copper, 100c = 1s, 100s = 1g). The turn-in response
                // path syncs inventory + copper afterwards, so the
                // client coin display updates without a special sync.
                if(a.n <= 0) return false;
                int newtotal = rpg::addcopper(name, a.n);
                if(newtotal < 0) return false;
                int g = a.n / 10000, rem = a.n % 10000;
                int s = rem / 100, c = rem % 100;
                defformatstring(amt)("%d copper", c);
                if(g > 0 && s > 0 && c > 0) formatstring(amt)("%d gold %d silver %d copper", g, s, c);
                else if(g > 0 && s > 0) formatstring(amt)("%d gold %d silver", g, s);
                else if(g > 0 && c > 0) formatstring(amt)("%d gold %d copper", g, c);
                else if(s > 0 && c > 0) formatstring(amt)("%d silver %d copper", s, c);
                else if(g > 0) formatstring(amt)("%d gold", g);
                else if(s > 0) formatstring(amt)("%d silver", s);
                defformatstring(msg)("Received: %s", amt);
                rpg_qmsg(cq, msg);
                return true;
            }
            case rpg::ACT_BGQUEUE:
            {
                // Battlegrounds (v0.1.40): Abbott's queue action. The
                // mode rides in a.item ("ctf"/"koth"/"tff"; anything
                // else is refused by bg_queue_join with a SERVMSG).
                return bg_queue_join(cq, a.item);
            }
            case rpg::ACT_GIVEFETCHXP:
            {
                const rpg::questdef *qd = rpg::questdefbyid(a.qid);
                if(!qd) return false;
                char item[64]; int amount = 0;
                if(!rpg::repeatableget(name, a.qid, item, sizeof(item), &amount)) return false;
                int iid = rpg::finditem(item);
                int reward = amount * (iid >= 0 ? rpg::item(iid).value : 0);
                if(reward < 1) return false;
                bool leveled = false;
                int newlevel = rpg::awardxp(name, reward, &leveled);
                if(newlevel < 0) return false;
                xp_granted += reward;
                if(leveled) rpg_levelupfx(cq, newlevel);
                return true;
            }
            case rpg::ACT_SPAWNCHAMPION:
                rpg_spawnchampion(cq);
                return true;
            case rpg::ACT_ROLLFETCH:
                return rpg::repeatableroll(name, a.qid);
        }
        return false;
    }

    // The client clicked a response button. Server-validated: session must
    // exist, the button index must be one we sent, the player must still be
    // alive and in range, and response conditions are re-checked.
    void rpg_respond(clientinfo *cq, int idx)
    {
        if(!rpg::connected() || !cq || !cq->name[0]) return;
        if(cq->state.ai.type != ai::AI_TYPE_NONE) return;
        if(!rpg::mapactive(smapname)) return;
        rpg_talksession *t = rpg_findtalk(cq->clientnum);
        if(!t) return;
        if(cq->state.state != CS_ALIVE) { rpg_closetalk(cq); return; }
        const rpg::npcdef *nd = rpg::npcat(t->npcid);
        // v0.1.25: horizontal distance, same 16u range as rpg_talk, so a
        // dialogue started in range cannot close on the first response.
        // Patrol NPCs (Dec 16) range-check against their live position.
        float npx = 0, npy = 0, npz = 0, npyaw = 0; bool npmoving = false;
        if(nd) rpg::npcpos(t->npcid, npx, npy, npz, npyaw, npmoving);
        if(!nd || vec(cq->state.o.x, cq->state.o.y, 0.0f).dist(vec(npx, npy, 0.0f)) > 36.0f)
        {
            rpg_qtoast(cq, false, "Too far away to talk.");
            rpg_closetalk(cq);
            return;
        }
        const rpg::dlggraph *g = rpg::questgraph(nd->dialogue);
        if(!g || t->nodeidx < 0 || t->nodeidx >= (int)g->nodes.size()) { rpg_closetalk(cq); return; }
        if(idx < 0) { rpg_closetalk(cq); return; } // v0.1.8: client X button
        if(idx >= (int)t->sentresp.size()) return; // forged index
        const rpg::dlgnode &node = g->nodes[t->nodeidx];
        int respidx = t->sentresp[idx];
        if(respidx < 0 || respidx >= (int)node.resp.size()) return;
        const rpg::dlgresponse &r = node.resp[respidx];
        // DIAGNOSTIC ONLY (v0.1.128, Maren crash): bracket the whole response
        // path so the last line before a crash names the step that died.
        diaglog("rpg: dlgdiag: respond player '%s' npc '%s' node '%s' resp %d '%s' nact %d goto '%s' close %d",
                cq->name, nd->id, node.id, respidx, r.text, (int)r.act.size(), r.gotonode, (int)r.close);
        // re-check response conditions (they could have changed)
        loopi((int)r.cond.size()) if(!rpg::dlgcondmet(cq->name, r.cond[i])) { rpg_closetalk(cq); return; }
        // Preflight (Dec 29 audit): every action that can fail is
        // checked BEFORE any mutation, and the action run itself is
        // one DB transaction. A turn-in can no longer half-grant
        // (items taken but quest still active, xp without the item)
        // on a failed action or a crash mid-sequence.
        loopi((int)r.act.size())
        {
            const rpg::dlgaction &a = r.act[i];
            bool ok = true;
            switch(a.verb)
            {
                case rpg::ACT_TAKEITEM:
                {
                    char item[64]; copystring(item, a.item, sizeof(item));
                    if(!strcmp(item, "rolled"))
                    { int amount = 0; if(!rpg::repeatableget(cq->name, a.qid, item, sizeof(item), &amount)) ok = false; }
                    if(ok && rpg::itemcount(cq->name, item) < a.count) ok = false;
                    break;
                }
                case rpg::ACT_GIVEITEM:
                    if(rpg::finditem(a.item) < 0 || a.count < 1) ok = false;
                    break;
                case rpg::ACT_COMPLETEQUEST:
                {
                    const rpg::questdef *qd = rpg::questdefbyid(a.qid);
                    int st = rpg::queststate(cq->name, a.qid);
                    if(!qd || st <= 0 || st == qd->finalstage || !rpg::questobjready(cq->name, a.qid)) ok = false;
                    break;
                }
                case rpg::ACT_GIVEMONEY: if(a.n <= 0) ok = false; break;
                case rpg::ACT_GIVEXP: if(a.n < 1) ok = false; break;
                case rpg::ACT_GIVEFETCHXP:
                {
                    char item[64]; int amount = 0;
                    if(!rpg::repeatableget(cq->name, a.qid, item, sizeof(item), &amount)) ok = false;
                    break;
                }
                default: break;
            }
            if(!ok) { diaglog("rpg: dlgdiag: action %d preflight FAILED, closing talk", i); rpg_closetalk(cq); return; }
        }
        int xp_granted = 0;
        rpg::dbtxn_begin();
        loopi((int)r.act.size())
        {
            diaglog("rpg: dlgdiag: action %d/%d verb %d qid %d item '%s' count %d n %d",
                    i, (int)r.act.size(), r.act[i].verb, r.act[i].qid, r.act[i].item, r.act[i].count, r.act[i].n);
            if(!rpg_doaction(cq, r.act[i], xp_granted))
            {
                diaglog("rpg: dlgdiag: action %d FAILED, rolling back, closing talk", i);
                rpg::dbtxn_rollback();
                rpg_closetalk(cq);
                return;
            }
            diaglog("rpg: dlgdiag: action %d done", i);
        }
        rpg::dbtxn_commit();
        diaglog("rpg: dlgdiag: syncinv start");
        rpg_syncinv(cq); // refresh xp/inventory/level + quest tracker
        diaglog("rpg: dlgdiag: syncinv done");
        if(r.close) { diaglog("rpg: dlgdiag: close flow"); rpg_closetalk(cq); return; }
        if(r.gotonode[0])
        {
            int target = -1;
            loopi((int)g->nodes.size()) if(!strcmp(g->nodes[i].id, r.gotonode)) { target = i; break; }
            if(target >= 0)
            {
                // goto lands when the target's when-clauses hold (a
                // goto-only node with no when-clauses always lands -
                // Dec 27: requiring nwhen>0 silently ate maren_offers
                // and errand_thanks, eating the letter quest offer);
                // otherwise fall back to entry selection.
                bool ok = true;
                if(ok) loopi((int)g->nodes[target].when.size())
                    if(!rpg::dlgcondmet(cq->name, g->nodes[target].when[i])) { ok = false; break; }
                diaglog("rpg: dlgdiag: goto '%s' target %d when-ok %d", r.gotonode, target, (int)ok);
                if(ok) { rpg_senddialog(cq, g, target, t->npcid); diaglog("rpg: dlgdiag: senddialog returned"); return; }
            }
            else diaglog("rpg: dlgdiag: goto '%s' target NOT FOUND, falling back to entry", r.gotonode);
            int entry = rpg::dlgnode_selectentry(g, cq->name);
            diaglog("rpg: dlgdiag: entry fallback %d", entry);
            if(entry >= 0) rpg_senddialog(cq, g, entry, t->npcid);
            else rpg_closetalk(cq);
        }
        else rpg_closetalk(cq); // no flow (shouldn't happen; data requires one)
    }

    void rpg_talk(clientinfo *cq, int npcidx)
    {
        // Mining channel interrupt (Dec 29): F-talk breaks the channel.
        if(cq && cq->state.ai.type == ai::AI_TYPE_NONE)
            rpg_gather_stop(cq, cq->clientnum, "You stop mining.", true);
        // v0.1.27 (item 1): NO silent failure here anymore. v0.1.26 F-talk
        // failed for every NPC with no message at all, and these three
        // early returns were the only paths that could produce exactly
        // that symptom once F reached the server (every later failure
        // already sends a visible message). Each now says why, in the
        // System tab, and logs the same to the console, so the next
        // playtest names the cause instead of going silent.
        if(!cq) return;
        if(!rpg::connected()) { rpg_qmsg(cq, "Talk is not available right now (character data is not ready)."); conoutf("rpg: talk: refused, character database not open"); return; }
        if(cq->state.ai.type != ai::AI_TYPE_NONE) { conoutf("rpg: talk: refused, talker is not a real player"); return; } // only real players talk; AI has no screen, so no player message
        if(!rpg::mapactive(smapname)) { rpg_qmsg(cq, "Talk is not available on this map."); conoutf("rpg: talk: refused, server map '%s' is not an RPG map", smapname); return; }
        conoutf("rpg: talk: request npcidx %d on map '%s'", npcidx, smapname);
        if(cq->state.state != CS_ALIVE) { rpg_qmsg(cq, "You must be alive to talk."); return; }
        // v0.1.26: the client sends the selected NPC index, but if that
        // index is stale/out of range on the server (client and server
        // tables ever disagreeing), silently returning made F-talk look
        // dead with no feedback at all — exactly Ed's v0.1.24/v0.1.25
        // Glimmer symptom ("press F to talk and that's it"). Fall back
        // to nearest-NPC resolution instead of a silent return, so a
        // stale index degrades to talking to the nearest NPC rather
        // than nothing happening.
        if(npcidx < 0 || !rpg::npcat(npcidx))
        {
            // The client sent no specific NPC (F pressed with nobody selected
            // or in sights) - resolve the nearest NPC inside talk range here;
            // the distance check below re-validates it.
            // v0.1.25: HORIZONTAL distance (XY only) with a 16u range. The old
            // 3D check measured to the NPC's base (z = ground) while the
            // player's origin sits eyeheight above ground, so standing next
            // to an NPC in open ground could still read >12u and F-talk
            // silently failed ("Too far away" only in the System tab, which
            // Ed read as "nothing happens"). Talking is about standing next
            // to someone, so height must not count.
            float best = 36.0f;
            npcidx = -1;
            loopi(rpg::npccount())
            {
                const rpg::npcdef *cand = rpg::npcat(i);
                if(!cand) continue;
                float cx = 0, cy = 0, cz = 0, cyaw = 0; bool cmoving = false;
                rpg::npcpos(i, cx, cy, cz, cyaw, cmoving); // patrol live pos (Dec 16)
                float d = vec(cq->state.o.x, cq->state.o.y, 0.0f).dist(vec(cx, cy, 0.0f));
                if(d <= best) { best = d; npcidx = i; }
            }
            if(npcidx < 0)
            {
                // Clear feedback (Dec 27): name the nearest NPC and how
                // far away they are, as a HUD toast, not a silent fail.
                float ndist = 1e18f; const char *nname = NULL;
                loopi(rpg::npccount())
                {
                    const rpg::npcdef *cand = rpg::npcat(i);
                    if(!cand) continue;
                    float cx = 0, cy = 0, cz = 0, cyaw = 0; bool cmoving = false;
                    rpg::npcpos(i, cx, cy, cz, cyaw, cmoving);
                    float d = vec(cq->state.o.x, cq->state.o.y, 0.0f).dist(vec(cx, cy, 0.0f));
                    if(d < ndist) { ndist = d; nname = cand->name; }
                }
                if(nname) { defformatstring(tm)("Too far to talk - %s is %d paces away. Move closer and press F.", nname, (int)ndist); rpg_qtoast(cq, false, tm); }
                else rpg_qtoast(cq, false, "No one nearby to talk to.");
                return;
            }
        }
        const rpg::npcdef *nd = rpg::npcat(npcidx);
        // v0.1.26: never fail silently here. An empty dialogue used to
        // return with no message at all, which Ed reads as "nothing
        // happens". Say so visibly instead.
        if(!nd || !nd->dialogue[0]) { rpg_qmsg(cq, "They have nothing to say."); return; }
        // v0.1.27 (item 1): trace the resolved NPC so the console shows
        // exactly which entry talk reached and how it routes.
        float npx = 0, npy = 0, npz = 0, npyaw = 0; bool npmoving = false;
        rpg::npcpos(npcidx, npx, npy, npz, npyaw, npmoving); // patrol live pos (Dec 16)
        conoutf("rpg: talk: npc %d id '%s' dialogue '%s' type '%s' at %.0f %.0f", npcidx, nd->id, nd->dialogue, nd->type, npx, npy);
        if(vec(cq->state.o.x, cq->state.o.y, 0.0f).dist(vec(npx, npy, 0.0f)) > 36.0f)
        {
            // Dec 27 leveling fix: the requested NPC is out of range
            // (stale selection). If another NPC is inside talk range,
            // talk to the nearest one instead of silently eating the
            // press; only fail, with a clear toast, when nobody is near.
            float best = 36.0f; int nearidx = -1;
            loopi(rpg::npccount())
            {
                if(!rpg::npcat(i)) continue;
                float cx = 0, cy = 0, cz = 0, cyaw = 0; bool cmoving = false;
                rpg::npcpos(i, cx, cy, cz, cyaw, cmoving);
                float d = vec(cq->state.o.x, cq->state.o.y, 0.0f).dist(vec(cx, cy, 0.0f));
                if(d <= best) { best = d; nearidx = i; }
            }
            if(nearidx < 0)
            {
                defformatstring(tm)("Too far to talk - move closer to %s and press F.", nd->name);
                rpg_qtoast(cq, false, tm);
                return;
            }
            conoutf("rpg: talk: requested npc %d out of range, resolving nearest npc %d", npcidx, nearidx);
            npcidx = nearidx;
            nd = rpg::npcat(npcidx);
            if(!nd || !nd->dialogue[0]) { rpg_qtoast(cq, false, "They have nothing to say."); return; }
            rpg::npcpos(npcidx, npx, npy, npz, npyaw, npmoving);
        }
        // v0.1.23 VENDOR: Glimmer's dialogue marker opens the vendor GUI
        // instead of a quest dialogue graph. Client requests fresh inv sync
        // (N_RPG_INVL) when the GUI opens, like rpginventory does.
        // v0.1.26: accept EITHER signal — the "vendor_main" dialogue
        // marker OR the npcdef type "vendor" (editor Phase 1). Vendor
        // talk never worked in-game (v0.1.24/v0.1.25: prompt showed,
        // F did nothing, no error), and the single-marker check is the
        // one vendor-only branch in this function; a second, independent
        // signal makes a marker mismatch unable to silently kill the
        // shop again. Quest NPCs (type questgiver, *_main dialogue)
        // match neither signal and flow to dialogue as before.
        // PvP vendor (Oct 31): Blasque's dialogue "vendor_pvp" routes
        // here too, and the reply carries WHICH vendor (0 = Glimmer,
        // 1 = Blasque) so the client opens the right shop menu. The
        // vendor id is derived from the dialogue key OR the stable npc
        // id, never from position: Glimmer keeps vendor 0 and her
        // existing menu exactly. N_RPG_VENDOR payload grows token+int
        // (msgsizes 1 -> 2); client and server ship in one build.
        if(!strcmp(nd->dialogue, "vendor_main") || !strcmp(nd->dialogue, "vendor_pvp") || !strcmp(nd->type, "vendor"))
        {
            int vendorid = (!strcmp(nd->dialogue, "vendor_pvp") || !strcmp(nd->id, "blasque")) ? 1 : 0;
            conoutf("rpg: talk: opening vendor GUI for npc '%s' (vendor %d)", nd->id[0] ? nd->id : "?", vendorid);
            // v0.1.30 ROOT CAUSE: this was sendf(..., "r", N_RPG_VENDOR).
            // In sendf, 'r' is the reliable flag, not a format code, so
            // "r" alone consumed NO vararg and sent an EMPTY packet:
            // the client never received N_RPG_VENDOR, the handler never
            // ran, and F looked dead with no error anywhere. Every
            // other server send uses "ri..." so the message type is
            // the first int in the packet. Vendor now does the same.
            // PvP vendor (Oct 31): the vendor id rides along (0 Glimmer,
            // 1 Blasque); see the branch comment above.
            sendf(cq->clientnum, 1, "rii", N_RPG_VENDOR, vendorid);
            return;
        }
        const rpg::dlggraph *g = rpg::questgraph(nd->dialogue);
        if(!g)
        {
            // Oct 21: this branch means the quest content failed to load
            // server-side (nqgraphs == 0) - the graph names themselves are
            // verified against the NPC table at content validation. Log the
            // miss so the cause is identifiable from the console/System tab.
            conoutf("rpg: talk: no dialogue graph '%s' for npc '%s' (quest content not loaded?)",
                    nd->dialogue[0] ? nd->dialogue : "?", nd->id[0] ? nd->id : "?");
            rpg_qmsg(cq, "They have nothing to say.");
            return;
        }
        int entry = rpg::dlgnode_selectentry(g, cq->name);
        if(entry < 0)
        {
            rpg_qmsg(cq, "They have nothing to say.");
            return;
        }
        rpg_senddialog(cq, g, entry, npcidx);
    }


    // --- NPC patrol (Dec 16, Ed): town knight walks the town/castle
    // roads, stops to talk for quests, resumes when the chat closes.
    // Server-authoritative: state per NPC index, position replicated
    // ~5x/sec via N_RPG_NPCPOS (protocol 285). Waypoints/speed/pause
    // are data (ss_npc_patrol* in npcs_<map>.cfg). While any talk
    // session with the NPC is open he stands still and faces the
    // talker; the session closing (response close, X, walk-away,
    // disconnect) is what resumes the loop - no extra signal needed.
    struct rpg_patrolstate
    {
        bool init;
        float x, y, z, yaw;
        int target;      // patrol point index being walked to
        int pauseuntil;  // totalmillis when the waypoint pause ends
        bool moving;
        // Navmesh (Dec 17): Detour sub-waypoints to the current patrol
        // point; empty = walk the authored point directly (fallback).
        float navpoints[64][3]; int navcount = 0, navidx = 0, navtarget = -1;
    };
    static rpg_patrolstate rpg_patrols[rpg::MAXNPCS];
    static int rpg_patrol_lasttick = 0;
    static int rpg_patrol_lastsend = 0;
    static void rpg_patrolreset()
    {
        loopi(rpg::MAXNPCS) rpg_patrols[i].init = false;
        rpg_patrol_lasttick = 0;
        rpg_patrol_lastsend = 0;
    }
    static void rpg_patroltick()
    {
        if(!rpg::mapactive(smapname) || rpg::bgmap(smapname)) return;
        int now = totalmillis;
        float dt = rpg_patrol_lasttick ? (now - rpg_patrol_lasttick) / 1000.0f : 0.0f;
        rpg_patrol_lasttick = now;
        if(dt < 0) dt = 0; else if(dt > 0.25f) dt = 0.25f; // hitch clamp
        bool sendnow = now - rpg_patrol_lastsend >= 200;
        if(sendnow) rpg_patrol_lastsend = now;
        loopi(rpg::npccount())
        {
            const rpg::npcdef *nd = rpg::npcat(i);
            if(!nd || nd->npatrol < 2) continue;
            rpg_patrolstate &ps = rpg_patrols[i];
            if(!ps.init)
            {
                ps.init = true;
                ps.x = nd->patrol[0][0]; ps.y = nd->patrol[0][1]; ps.z = nd->patrol[0][2];
                ps.yaw = nd->yaw; ps.target = 1 % nd->npatrol;
                ps.pauseuntil = now + 2000; ps.moving = false; ps.navcount = 0; ps.navidx = 0; ps.navtarget = -1;
                conoutf("rpg: patrol: '%s' starts loop of %d points at %.0f %.0f", nd->id, nd->npatrol, ps.x, ps.y);
            }
            // Talk hold: any open session with this NPC stops him and
            // turns him to the talker (nearest session wins).
            clientinfo *talker = NULL;
            rpg_talksinit();
            loopj(MAXTALKSESSIONS)
            {
                if(rpg_talks[j].clientnum < 0 || rpg_talks[j].npcid != i) continue;
                loopvk(clients) if(clients[k]->clientnum == rpg_talks[j].clientnum) { talker = clients[k]; break; }
                if(talker) break;
            }
            if(talker)
            {
                ps.moving = false;
                // NPC live yaw is render-space for mdlyaw 90 models
                // (render yaw = entity yaw - mdlyaw), so the heading
                // toward the talker needs the -90 correction or he
                // faces sideways (Edmund, Dec 18 2026).
                ps.yaw = -atan2(talker->state.o.x - ps.x, talker->state.o.y - ps.y) / RAD - 90.0f;
                ps.pauseuntil = now + 1000; // brief stand after chat closes
            }
            else if(now < ps.pauseuntil)
            {
                ps.moving = false;
            }
            else if(dt > 0)
            {
                // Navmesh route to this patrol point (recomputed when the
                // target changes; authored points are feet z). Fallback:
                // direct walk, exactly as before.
                if(ps.navtarget != ps.target)
                {
                    ps.navtarget = ps.target; ps.navcount = 0; ps.navidx = 0;
                    if(rpg::navload(smapname))
                        ps.navcount = rpg::navpath(ps.x, ps.y, ps.z,
                            nd->patrol[ps.target][0], nd->patrol[ps.target][1], nd->patrol[ps.target][2],
                            ps.navpoints, 64, false);
                    while(ps.navidx < ps.navcount &&
                          sqrtf((ps.x-ps.navpoints[ps.navidx][0])*(ps.x-ps.navpoints[ps.navidx][0]) +
                                (ps.y-ps.navpoints[ps.navidx][1])*(ps.y-ps.navpoints[ps.navidx][1])) < 6.0f)
                        ps.navidx++;
                }
                bool navfinal = ps.navidx >= ps.navcount - 1;
                float tx = ps.navidx < ps.navcount ? ps.navpoints[ps.navidx][0] : nd->patrol[ps.target][0];
                float ty = ps.navidx < ps.navcount ? ps.navpoints[ps.navidx][1] : nd->patrol[ps.target][1];
                float tz = ps.navidx < ps.navcount ? ps.navpoints[ps.navidx][2] : nd->patrol[ps.target][2];
                float dx = tx - ps.x, dy = ty - ps.y, dz = tz - ps.z;
                float dist = sqrtf(dx*dx + dy*dy);
                float speed = nd->patrolspeed > 0 ? nd->patrolspeed : 32.0f;
                float step = speed * dt;
                if(dist <= max(step, 1.0f) && !navfinal)
                {
                    ps.x = tx; ps.y = ty; ps.z = tz; ps.navidx++; ps.moving = true;
                }
                else if(dist <= max(step, 1.0f))
                {
                    ps.x = tx; ps.y = ty; ps.z = tz; ps.moving = false; ps.navtarget = -1;
                    // Per-point pause (Dec 17): dense navmesh points carry
                    // pause 0 so he walks through them; main stops carry
                    // the stand time. <0 = the ss_npc_patrolpause default.
                    float ppause = nd->patrolpauses[ps.target];
                    if(ppause < 0) ppause = nd->patrolpause > 0 ? nd->patrolpause : 0.0f;
                    ps.target = (ps.target + 1) % nd->npatrol;
                    ps.pauseuntil = now + int(ppause * 1000.0f);
                }
                else
                {
                    ps.x += dx / dist * step;
                    ps.y += dy / dist * step;
                    ps.z += dz * (step / dist);
                    // Render-space live yaw, mdlyaw 90: -90 (see talk hold).
                    ps.yaw = -atan2(dx, dy) / RAD - 90.0f;
                    ps.moving = true;
                }
            }
            rpg::npcsetlive(i, ps.x, ps.y, ps.z, ps.yaw, ps.moving, true);
            if(sendnow)
                sendf(-1, 1, "ri7", N_RPG_NPCPOS, i,
                      int(ps.x * DMF), int(ps.y * DMF), int(ps.z * DMF),
                      int(ps.yaw * DMF), ps.moving ? 1 : 0);
        }
    }

    // --- RPG: Party + safety v1 (Oct 19, additive) ---
    // Server-managed parties for RPG play. Parties are session state (not
    // persisted); mute/block lists persist in rpg.db via rpg::ismuted etc.
    // Commands are chat lines starting with '/' (typed in the World tab or
    // console via say): /pinvite /paccept /pdecline /pleave /proster,
    // /mute /block /report, /phelp. All feedback goes to the System tab
    // via rpg_qmsg.

    static rpg_party *rpg_findparty(const char *name)
    {
        if(!name || !name[0]) return NULL;
        loopv(rpg_parties)
        {
            rpg_party &p = rpg_parties[i];
            if(rpg_pslot_find(p.members, p.nmembers, name) >= 0) return &p;
        }
        return NULL;
    }
    // MMO phase 2 (Nov 27): loot ownership. A drop is owned by the
    // character name stamped at kill/drop time ("" = unowned, anyone
    // may take it). The owner or a member of the owner's party may pick
    // it up; anyone else is silently denied (the drop stays for its
    // owner until it expires). Names, not clientnums: a reconnect gets
    // a new clientnum, but the character name is stable.
    static bool rpg_lootcanpick(clientinfo *cq, const char *owner)
    {
        if(!owner || !owner[0]) return true;
        if(!strcmp(cq->name, owner)) return true;
        rpg_party *p = rpg_findparty(owner);
        if(!p) return false;
        return rpg_pslot_find(p->members, p->nmembers, cq->name) >= 0;
    }
    static clientinfo *rpg_findclient(const char *name)
    {
        if(!name || !name[0]) return NULL;
        loopv(clients)
        {
            clientinfo *t = clients[i];
            if(t->state.ai.type != ai::AI_TYPE_NONE) continue;
            if(!strcmp(t->name, name)) return t;
        }
        return NULL;
    }
    // Dec 15 name resolver (friend/clan): typed names match real
    // characters case-insensitively, online first then the DB, and
    // callers store/use the canonical spelling. Ed typed Mario's
    // name with different case: friend-add created a dead "never"
    // row and clan invite found nobody, while Who-tab (exact name)
    // worked.
    static clientinfo *rpg_findclient_ci(const char *name)
    {
        if(!name || !name[0]) return NULL;
        loopv(clients)
        {
            clientinfo *t = clients[i];
            if(t->state.ai.type != ai::AI_TYPE_NONE) continue;
            if(!strcasecmp(t->name, name)) return t;
        }
        return NULL;
    }
    static bool rpg_resolvename(const char *typed, char *out, int outlen)
    {
        if(out && outlen > 0) out[0] = '\0';
        if(!typed || !typed[0]) return false;
        clientinfo *t = rpg_findclient_ci(typed);
        if(t) { copystring(out, t->name, outlen); return out[0] != '\0'; }
        return rpg::resolvecharname(typed, out, outlen);
    }
    static void rpg_party_say(rpg_party *p, const char *line, clientinfo *except = NULL)
    {
        if(!p || !line) return;
        loopi(p->nmembers)
        {
            clientinfo *m = rpg_findclient(p->members[i]);
            if(m && m != except) rpg_qmsg(m, line);
        }
    }
    // Clan invite prompt sync (Dec 29, Ed): the pending clan invite
    // rides N_RPG_PARTY as a "claninvite" line (inviter, clan name,
    // tag; empty inviter = no pending invite, window clears), so
    // the client window needs no new packet or protocol bump. Sent
    // standalone on invite/accept/decline/expire/disband and
    // appended to every party sync, so a reconnect or map change
    // re-syncs the window from server truth.
    static void rpg_claninvite_line(clientinfo *cq, char *out, int outlen)
    {
        loopv(rpg_claninvites) if(!strcmp(rpg_claninvites[i].target, cq->name))
        {
            string cname, ctag;
            rpg::clan_info(rpg_claninvites[i].clan_id, cname, ctag, NULL);
            snprintf(out, outlen, "claninvite\x1f%s\x1f%s\x1f%s",
                rpg_claninvites[i].inviter, cname, ctag);
            return;
        }
        snprintf(out, outlen, "claninvite\x1f");
    }
    static void rpg_claninvite_sync(clientinfo *cq)
    {
        if(!cq) return;
        char payload[512];
        rpg_claninvite_line(cq, payload, sizeof(payload));
        sendf(cq->clientnum, 1, "ris", N_RPG_PARTY, payload);
    }
    // Party frames sync (Dec 16, Ed): push the roster the left-side
    // HUD frames draw. One payload per recipient: header line, then
    // a line per member with live hp/mana. A pending invitee with no
    // party gets the invite header so the client can prompt. The
    // claninvite line is always appended (Dec 29).
    static void rpg_party_sync(clientinfo *cq)
    {
        if(!cq) return;
        // Dec 29: a full roster payload overflows a 260-char string
        // (truncated mid-line server-side, packet desync on the
        // client's 260-char read). Build in 2048 like the parser.
        char payload[2048];
        char clanline[512];
        rpg_claninvite_line(cq, clanline, sizeof(clanline));
        rpg_party *p = rpg_findparty(cq->name);
        if(!p)
        {
            loopv(rpg_parties)
            {
                rpg_party &ip = rpg_parties[i];
                if(rpg_pslot_find(ip.invites, ip.ninvites, cq->name) >= 0)
                {
                    snprintf(payload, sizeof(payload), "invite\x1f%s\n%s", ip.leader, clanline);
                    sendf(cq->clientnum, 1, "ris", N_RPG_PARTY, payload);
                    return;
                }
            }
            snprintf(payload, sizeof(payload), "none\n%s", clanline);
            sendf(cq->clientnum, 1, "ris", N_RPG_PARTY, payload);
            return;
        }
        snprintf(payload, sizeof(payload), "party\x1f%d\x1f%s", p->id, p->leader);
        loopi(p->nmembers)
        {
            clientinfo *m = rpg_findclient(p->members[i]);
            int hp = 0, maxhp = 0, mana = 0, maxmana = 0, level = 1, xp = 0;
            if(m) { hp = max(m->state.health, 0); maxhp = max(m->state.maxhealth, 0); }
            rpg::getmana(p->members[i], mana, maxmana);
            rpg::getstats(p->members[i], level, xp);
            string modeldir; modeldir[0] = '\0';
            rpg::charmodel(p->members[i], modeldir, sizeof(modeldir));
            defformatstring(line)("\n%s\x1f%d\x1f%d\x1f%d\x1f%d\x1f%d\x1f%d\x1f%s\x1f%d",
                p->members[i], !strcmp(p->members[i], p->leader) ? 1 : 0,
                hp, maxhp, mana, maxmana, level, modeldir, m ? 1 : 0);
            concatstring(payload, line, sizeof(payload));
        }
        concatstring(payload, "\n", sizeof(payload));
        concatstring(payload, clanline, sizeof(payload));
        sendf(cq->clientnum, 1, "ris", N_RPG_PARTY, payload);
    }
    static void rpg_party_syncall(rpg_party *p)
    {
        if(!p) return;
        // copy names first: a sync cannot mutate the party, but keep
        // the loop honest if that ever changes
        string names[RPG_PARTY_MAX]; int n = p->nmembers;
        loopi(n) copystring(names[i], p->members[i]);
        loopi(n) { clientinfo *m = rpg_findclient(names[i]); if(m) rpg_party_sync(m); }
    }
    // Solo party with nobody invited is dead weight (declined invite):
    // drop it and clear the leader's frames.
    static void rpg_party_prune(rpg_party *p)
    {
        if(!p || p->nmembers > 1 || p->ninvites > 0) return;
        string leader; copystring(leader, p->leader);
        int pid = p->id;
        loopv(rpg_parties) if(rpg_parties[i].id == pid) { rpg_parties.remove(i); break; }
        clientinfo *l = rpg_findclient(leader);
        if(l) rpg_party_sync(l);
    }
    // Invite expiry (Dec 29, Ed): pending group/clan invites live
    // RPG_INVITE_TTL_MS. On expiry the prompt window clears on the
    // invitee (sync) and both sides get a toast, so nobody is left
    // staring at a dead Accept button or waiting on a ghost invite.
    // Throttled to 1s; no-op when nothing is pending.
    static void rpg_invite_tick()
    {
        static int lastcheck = 0;
        if(totalmillis - lastcheck < 1000) return;
        lastcheck = totalmillis;
        loopvrev(rpg_claninvites) if(totalmillis >= rpg_claninvites[i].expires)
        {
            string target, inviter;
            copystring(target, rpg_claninvites[i].target);
            copystring(inviter, rpg_claninvites[i].inviter);
            rpg_claninvites.remove(i);
            clientinfo *t = rpg_findclient(target);
            if(t)
            {
                defformatstring(m)("Clan invite from %s expired.", inviter);
                rpg_qtoast(t, false, m);
                rpg_claninvite_sync(t);
            }
            clientinfo *inv = rpg_findclient(inviter);
            if(inv) { defformatstring(m)("Your clan invite to %s expired.", target); rpg_qtoast(inv, false, m); }
        }
        loopvrev(rpg_parties)
        {
            rpg_party &p = rpg_parties[i];
            for(int k = p.ninvites - 1; k >= 0; k--) if(totalmillis >= p.inviteexpires[k])
            {
                string target, leader;
                copystring(target, p.invites[k]);
                copystring(leader, p.leader);
                rpg_party_invitedel(&p, target);
                clientinfo *t = rpg_findclient(target);
                if(t)
                {
                    defformatstring(m)("Group invite from %s expired.", leader);
                    rpg_qtoast(t, false, m);
                    rpg_party_sync(t);
                }
                clientinfo *l = rpg_findclient(leader);
                if(l) { defformatstring(m)("Your group invite to %s expired.", target); rpg_qtoast(l, false, m); }
            }
            if(p.nmembers <= 1 && p.ninvites <= 0) rpg_party_prune(&rpg_parties[i]);
        }
    }
    static void rpg_party_roster(clientinfo *cq)
    {
        rpg_party *p = rpg_findparty(cq->name);
        if(!p) { rpg_qmsg(cq, "Party: you are not in a party. (/pinvite <name> to start one)"); return; }
        string buf;
        formatstring(buf)("Party #%d (leader: %s):", p->id, p->leader);
        loopi(p->nmembers)
        {
            if(i) concatstring(buf, ",");
            concatstring(buf, " ");
            concatstring(buf, p->members[i]);
            if(!strcmp(p->members[i], p->leader)) concatstring(buf, " [L]");
        }
        rpg_qmsg(cq, buf);
    }
    static void rpg_party_disband(rpg_party *p, const char *reason)
    {
        if(!p) return;
        defformatstring(msg)("Party #%d disbanded (%s).", p->id, reason ? reason : "leader left");
        rpg_party_say(p, msg);
        string names[RPG_PARTY_MAX]; int n = p->nmembers;
        loopi(n) copystring(names[i], p->members[i]);
        int pid = p->id;
        loopv(rpg_parties) if(rpg_parties[i].id == pid) { rpg_parties.remove(i); break; }
        loopi(n) { clientinfo *m = rpg_findclient(names[i]); if(m) rpg_party_sync(m); }
    }
    // Chat command dispatcher. Returns true when the line was a command.
    static bool rpg_chatcmd(clientinfo *cq, const char *text)
    {
        if(!cq || !text || text[0] != '/') return false;
        // split "/cmd args..."
        string cmd, args;
        const char *sp = strchr(text, ' ');
        if(sp) { copystring(cmd, text, min(int(sp - text) + 1, (int)sizeof(cmd))); copystring(args, sp + 1); }
        else { copystring(cmd, text); args[0] = '\0'; }
        // Dec 11 chat overhaul: trim leading spaces once. CubeScript concat
        // in the social window sent "/friendremove  Name" (two spaces) and
        // args arrived as " Name": exact-match DELETEs missed and friend
        // adds stored a poisoned leading-space row. MaNGOS normalizes the
        // target name server-side (normalizePlayerName); we trim here so
        // every command benefits, whatever client sent it.
        { const char *a = args; while(*a == ' ') a++; if(a != args) memmove(args, a, strlen(a) + 1); }
        // Dec 15: trailing spaces too (typed names in the social
        // window); name commands below resolve case-insensitively.
        { int n = strlen(args); while(n > 0 && (args[n-1] == ' ' || args[n-1] == '\t')) args[--n] = '\0'; }
        // ---- /phelp ----
        if(!strcmp(cmd, "/phelp"))
        {
            rpg_qmsg(cq, "Chat: /w <name> <msg> (whisper) /r <msg> (reply) /g <msg> (clan) /world|/clan|/system <msg>");
            rpg_qmsg(cq, "Party: /pinvite <name> /paccept /pdecline /pleave /pkick <name> /proster");
            rpg_qmsg(cq, "Safety: /mute <name> (toggle) /block <name> (toggle) /report <name> [reason]");
            rpg_qmsg(cq, "Clan: /clancreate <name> <tag> /claninvite <name> /clanaccept /clandecline");
            rpg_qmsg(cq, "Clan: /clanleave /clankick <name> /clanpromote|/clandemote <name> /clandisband /clanroster");
            rpg_qmsg(cq, "Clan: /clanmotd <text> /claninfo <text> /clannote <name> <text> /clanonote <name> <text> /clanlog");
            rpg_qmsg(cq, "Clan: /clanrankadd [name] /clanrankdel /clanrankname <#> <name> /clanrankpriv <#> <priv> <0|1>");
            rpg_qmsg(cq, "Social: /friendadd <name> /friendremove <name> /friends /who [zone]");
            return true;
        }
        // ---- /w (whisper fallback, WoW chat Phase 3) ----
        // The client normally parses /w first and sends N_RPG_WHISPER; a raw
        // N_TEXT "/w ..." still lands here (old clients, console say) and
        // gets the same delivery. /r has no server fallback: the reply
        // target lives on the sending client only.
        if(!strcmp(cmd, "/w") || !strcmp(cmd, "/whisper") || !strcmp(cmd, "/t") || !strcmp(cmd, "/tell"))
        {
            const char *sp2 = strchr(args, ' ');
            if(!sp2) { rpg_qmsg(cq, "Usage: /w <name> <message>"); return true; }
            const char *msg = sp2 + 1; while(*msg == ' ') msg++;
            if(!msg[0]) { rpg_qmsg(cq, "Usage: /w <name> <message>"); return true; }
            string target; copystring(target, args, min(int(sp2 - args) + 1, (int)sizeof(target)));
            rpg_whisper(cq, target, msg);
            return true;
        }
        // ---- /g (clan fallback, WoW chat Phase 3) ----
        // Same split as /w: the client normally sends N_RPG_CLANSAY; a raw
        // N_TEXT "/g ..." lands here.
        if(!strcmp(cmd, "/g") || !strcmp(cmd, "/guild"))
        {
            if(!args[0]) { rpg_qmsg(cq, "Usage: /g <message>"); return true; }
            if(!rpg_clansay(cq, args)) rpg_qmsg(cq, "You are not in a clan. (/clancreate <name> <tag>)");
            return true;
        }
        // ---- quest sharing (Dec 29 audit) ----
        if(!strcmp(cmd, "/qaccept")) { rpg_questshare(cq, 1, 0); return true; }
        if(!strcmp(cmd, "/qdecline")) { rpg_questshare(cq, 2, 0); return true; }
        if(!strcmp(cmd, "/qshare"))
        {
            int qid = args[0] ? atoi(args) : 0;
            if(qid <= 0) { rpg_qmsg(cq, "Usage: /qshare <quest id> (or the Share button in the quest log)"); return true; }
            rpg_questshare(cq, 0, qid);
            return true;
        }
        // ---- /pinvite ----
        if(!strcmp(cmd, "/pinvite"))
        {
            if(!args[0]) { rpg_qtoast(cq, false, "Usage: /pinvite <name>"); return true; }
            clientinfo *t = rpg_findclient_ci(args);
            if(!t) { defformatstring(m)("No player named '%s' is online.", args); rpg_qtoast(cq, false, m); return true; }
            if(t == cq) { rpg_qtoast(cq, false, "You can't invite yourself."); return true; }
            if(rpg::isblocked(t->name, cq->name)) { rpg_qtoast(cq, false, "That player is not accepting your invites."); return true; }
            // MaNGOS HandleGroupInviteOpcode order: target already in
            // a group OR already holding an invite is rejected first,
            // then leader permission, then full.
            if(rpg_findparty(t->name)) { rpg_qtoast(cq, false, "They are already in a party."); return true; }
            loopv(rpg_parties) if(rpg_pslot_find(rpg_parties[i].invites, rpg_parties[i].ninvites, t->name) >= 0)
                { rpg_qtoast(cq, false, "They already have a party invite pending."); return true; }
            rpg_party *p = rpg_findparty(cq->name);
            if(p && strcmp(p->leader, cq->name)) { rpg_qtoast(cq, false, "You are not the party leader."); return true; }
            if(!p)
            {
                rpg_party np; np.id = rpg_nextpartyid++;
                copystring(np.leader, cq->name);
                np.nmembers = 0; np.ninvites = 0;
                rpg_pslot_add(np.members, np.nmembers, cq->name);
                rpg_parties.add(np); p = &rpg_parties.last();
                defformatstring(m)("Party #%d formed. You are the leader.", p->id); rpg_qtoast(cq, true, m);
            }
            if(p->nmembers >= RPG_PARTY_MAX) { rpg_qtoast(cq, false, "Party is full (5)."); return true; }
            if(rpg_pslot_find(p->invites, p->ninvites, t->name) >= 0) { rpg_qtoast(cq, false, "Invite already pending."); return true; }
            if(!rpg_pslot_add(p->invites, p->ninvites, t->name)) { rpg_qtoast(cq, false, "Too many group invites pending."); return true; }
            p->inviteexpires[p->ninvites - 1] = totalmillis + RPG_INVITE_TTL_MS;
            // Dec 29: party actions logged NOTHING, so the journal
            // could not show the invite that hung both clients.
            conoutf("rpg: party invite: '%s' -> '%s' (party #%d, %d member(s))", cq->name, t->name, p->id, p->nmembers);
            defformatstring(m)("Group invite sent to %s.", t->name); rpg_qtoast(cq, true, m);
            defformatstring(im)("%s invites you to a group.", cq->name);
            rpg_qtoast(t, true, im);
            rpg_party_syncall(p);
            rpg_party_sync(t);
            return true;
        }
        // ---- /paccept ----
        if(!strcmp(cmd, "/paccept"))
        {
            if(rpg_findparty(cq->name))
            {
                loopv(rpg_parties) rpg_party_invitedel(&rpg_parties[i], cq->name);
                rpg_party_sync(cq);
                rpg_qtoast(cq, false, "You are already in a party.");
                return true;
            }
            loopv(rpg_parties)
            {
                rpg_party &p = rpg_parties[i];
                if(rpg_pslot_find(p.invites, p.ninvites, cq->name) >= 0)
                {
                    rpg_party_invitedel(&p, cq->name);
                    if(p.nmembers >= RPG_PARTY_MAX) { rpg_party_sync(cq); rpg_qtoast(cq, false, "That party is full."); return true; }
                    rpg_pslot_add(p.members, p.nmembers, cq->name);
                    conoutf("rpg: party accept: '%s' joined party #%d (leader '%s', %d member(s))", cq->name, p.id, p.leader, p.nmembers);
                    defformatstring(m)("%s joined Party #%d.", cq->name, p.id);
                    rpg_party_say(&p, m);
                    { defformatstring(tm)("You joined %s's group.", p.leader); rpg_toast(cq, true, tm); }
                    rpg_party_syncall(&p);
                    rpg_party_roster(cq);
                    return true;
                }
            }
            rpg_qtoast(cq, false, "No pending party invite.");
            return true;
        }
        // ---- /pdecline ----
        if(!strcmp(cmd, "/pdecline"))
        {
            loopv(rpg_parties)
            {
                rpg_party &p = rpg_parties[i];
                if(rpg_pslot_find(p.invites, p.ninvites, cq->name) >= 0)
                {
                    rpg_party_invitedel(&p, cq->name);
                    conoutf("rpg: party decline: '%s' declined party #%d (leader '%s')", cq->name, p.id, p.leader);
                    defformatstring(m)("%s declined your group invite.", cq->name);
                    clientinfo *l = rpg_findclient(p.leader);
                    if(l) rpg_qtoast(l, false, m);
                    rpg_qtoast(cq, true, "Invite declined.");
                    rpg_party_sync(cq);
                    rpg_party_prune(&p);
                    return true;
                }
            }
            rpg_qtoast(cq, false, "No pending party invite.");
            return true;
        }
        // ---- /pleave ----
        if(!strcmp(cmd, "/pleave"))
        {
            rpg_party *p = rpg_findparty(cq->name);
            if(!p) { rpg_qtoast(cq, false, "You are not in a party."); return true; }
            bool wasleader = !strcmp(p->leader, cq->name);
            if(wasleader && p->nmembers <= 1) { rpg_toast(cq, true, "Party disbanded."); rpg_party_disband(p, "leader left"); return true; }
            defformatstring(m)("%s left the party.", cq->name);
            // remove member, then announce (p may be reallocated; find again)
            int pid = p->id;
            rpg_pslot_del(p->members, p->nmembers, cq->name);
            rpg_party *p2 = NULL;
            loopv(rpg_parties) if(rpg_parties[i].id == pid) { p2 = &rpg_parties[i]; break; }
            if(p2)
            {
                rpg_party_say(p2, m);
                if(wasleader && p2->nmembers > 0)
                {
                    copystring(p2->leader, p2->members[0]);
                    defformatstring(lm)("%s is now party leader.", p2->leader);
                    rpg_party_say(p2, lm);
                }
                if(p2->nmembers <= 1 && p2->ninvites <= 0) rpg_party_prune(p2);
                else rpg_party_syncall(p2);
            }
            rpg_party_sync(cq);
            rpg_qtoast(cq, true, "You left the party.");
            return true;
        }
        // ---- /pkick (Dec 16, Ed: menu invite flips to kick in party) ----
        if(!strcmp(cmd, "/pkick"))
        {
            rpg_party *p = rpg_findparty(cq->name);
            if(!p) { rpg_qtoast(cq, false, "You are not in a party."); return true; }
            if(strcmp(p->leader, cq->name)) { rpg_qtoast(cq, false, "Only the party leader can kick."); return true; }
            if(!args[0]) { rpg_qtoast(cq, false, "Usage: /pkick <name>"); return true; }
            int slot = -1;
            loopi(p->nmembers) if(!strcasecmp(p->members[i], args)) { slot = i; break; }
            if(slot < 0) { defformatstring(m)("%s is not in your party.", args); rpg_qtoast(cq, false, m); return true; }
            string kicked; copystring(kicked, p->members[slot]);
            if(!strcmp(kicked, cq->name)) { rpg_qtoast(cq, false, "You can't kick yourself. (/pleave)"); return true; }
            int pid = p->id;
            rpg_pslot_del(p->members, p->nmembers, kicked);
            defformatstring(m)("%s was removed from the party.", kicked);
            rpg_party *p2 = NULL;
            loopv(rpg_parties) if(rpg_parties[i].id == pid) { p2 = &rpg_parties[i]; break; }
            if(p2)
            {
                rpg_party_say(p2, m);
                if(p2->nmembers <= 1 && p2->ninvites <= 0) rpg_party_prune(p2);
                else rpg_party_syncall(p2);
            }
            clientinfo *t = rpg_findclient(kicked);
            if(t) { rpg_qtoast(t, false, "You were removed from the party."); rpg_party_sync(t); }
            { defformatstring(tm)("Removed %s from the party.", kicked); rpg_qtoast(cq, true, tm); }
            return true;
        }
        // ---- /proster ----
        if(!strcmp(cmd, "/proster") || !strcmp(cmd, "/party"))
        {
            rpg_party_sync(cq);
            rpg_party_roster(cq);
            return true;
        }
        // ---- /clancreate ----
        if(!strcmp(cmd, "/clancreate"))
        {
            // /clancreate <name> <tag>. The TAG is the last word and the
            // name is everything before it, so multi-word names work:
            // "/clancreate Broken Shield Broke" = name "Broken Shield",
            // tag "Broke". (The old first-space split made the tag
            // "Shield Broke" and rejected it as over 5 chars.) Runs of
            // spaces collapse; every outcome also pushes a result into
            // the clan window (rpg_clanresult), not just System chat.
            // Fee: 1 gold = COPPER_PER_GOLD copper (100c = 1s, 100s =
            // 1g), checked up front and deducted ONLY after the clan
            // row exists, so a rejected create never charges.
            string cname, ctag;
            {
                string flat; int fi = 0; bool pendingspace = false;
                for(const char *s = args; *s && fi < (int)sizeof(flat) - 1; s++)
                {
                    if(*s == ' ') { if(fi) pendingspace = true; continue; }
                    if(pendingspace && fi < (int)sizeof(flat) - 1) flat[fi++] = ' ';
                    pendingspace = false;
                    if(fi < (int)sizeof(flat) - 1) flat[fi++] = *s;
                }
                flat[fi] = '\0';
                const char *sp2 = strrchr(flat, ' ');
                if(!sp2) { rpg_clanresult(cq, false, "Usage: /clancreate <name> <tag>  (name 3-32 chars, tag 2-5 chars, cost 1 gold)"); return true; }
                copystring(cname, flat, min(int(sp2 - flat) + 1, (int)sizeof(cname)));
                copystring(ctag, sp2 + 1);
            }
            if(rpg::clan_of(cq->name) != 0) { rpg_clanresult(cq, false, "You are already in a clan."); return true; }
            if(strlen(cname) < 3 || strlen(cname) > 32) { rpg_clanresult(cq, false, "Clan name must be 3-32 characters (spaces allowed)."); return true; }
            if(strlen(ctag) < 2 || strlen(ctag) > 5) { rpg_clanresult(cq, false, "Clan tag must be 2-5 characters."); return true; }
            int copper = rpg::getcopper(cq->name);
            if(copper < rpg::COPPER_PER_GOLD)
            {
                int have = copper < 0 ? 0 : copper;
                defformatstring(m)("Creating a clan costs 1 gold. You have %dg %ds %dc.",
                    have / rpg::COPPER_PER_GOLD,
                    (have % rpg::COPPER_PER_GOLD) / rpg::COPPER_PER_SILVER,
                    have % rpg::COPPER_PER_SILVER);
                rpg_clanresult(cq, false, m);
                return true;
            }
            int id = rpg::clan_create(cname, ctag, cq->name);
            if(id < 0) { rpg_clanresult(cq, false, "That clan name is taken."); return true; }
            if(!rpg::spendcopper(cq->name, rpg::COPPER_PER_GOLD))
            {
                // Cannot happen after the check above on this thread;
                // if it ever does, undo the clan rather than keep a
                // free one or charge for a failed create.
                rpg::clan_disband(id);
                rpg_clanresult(cq, false, "Creating a clan costs 1 gold. You do not have enough gold.");
                return true;
            }
            sendf(cq->clientnum, 1, "ri2", N_RPG_GOLD, rpg::getcopper(cq->name));
            rpg::clan_log(id, cq->name, "created the clan", ""); // .148 log
            defformatstring(m)("Clan %s [%s] founded for 1 gold. You are the Leader.", cname, ctag);
            rpg_clanresult(cq, true, m);
            conoutf("rpg: clan #%d '%s' [%s] created by %s", id, cname, ctag, cq->name);
            // Founding a clan voids any invite pending on the founder.
            loopvrev(rpg_claninvites) if(!strcmp(rpg_claninvites[i].target, cq->name)) rpg_claninvites.remove(i);
            rpg_claninvite_sync(cq);
            rpg_syncclan(cq);
            rpg_social_sync(cq, SOC_ROSTER, "");
            return true;
        }
        // ---- /claninvite ----
        if(!strcmp(cmd, "/claninvite"))
        {
            if(!args[0]) { rpg_qtoast(cq, false, "Usage: /claninvite <name>"); return true; }
            int id = rpg::clan_of(cq->name);
            if(id <= 0) { rpg_qtoast(cq, false, "You are not in a clan."); return true; }
            // .148: invite is a privilege now, not a fixed Leader/Officer rule.
            if(!rpg::clan_haspriv(cq->name, rpg::CLAN_PRIV_INVITE)) { rpg_qtoast(cq, false, "Your rank cannot invite."); return true; }
            clientinfo *t = rpg_findclient_ci(args);
            if(!t) { defformatstring(m)("No player named '%s' is online.", args); rpg_qtoast(cq, false, m); return true; }
            if(t == cq) { rpg_qtoast(cq, false, "You can't invite yourself."); return true; }
            if(rpg::isblocked(t->name, cq->name)) { rpg_qtoast(cq, false, "That player is not accepting your invites."); return true; }
            if(rpg::clan_of(t->name) != 0) { rpg_qtoast(cq, false, "They are already in a clan."); return true; }
            loopv(rpg_claninvites) if(rpg_claninvites[i].clan_id == id && !strcmp(rpg_claninvites[i].target, t->name)) { rpg_qtoast(cq, false, "Invite already pending."); return true; }
            // One pending clan invite per player (Dec 29): a newer
            // invite supersedes an older clan's, so the prompt
            // window always shows the invite Accept will take.
            loopvrev(rpg_claninvites) if(!strcmp(rpg_claninvites[i].target, t->name)) rpg_claninvites.remove(i);
            rpg_claninvite inv; inv.clan_id = id; copystring(inv.target, t->name); copystring(inv.inviter, cq->name);
            inv.expires = totalmillis + RPG_INVITE_TTL_MS;
            rpg_claninvites.add(inv);
            string cname, ctag; rpg::clan_info(id, cname, ctag, NULL);
            defformatstring(m)("Clan invite sent to %s.", t->name); rpg_qtoast(cq, true, m);
            defformatstring(im)("%s invites you to clan %s [%s].", cq->name, cname, ctag);
            rpg_qtoast(t, true, im);
            rpg_claninvite_sync(t); // prompt window (Dec 29)
            return true;
        }
        // ---- /clanaccept ----
        if(!strcmp(cmd, "/clanaccept"))
        {
            if(rpg::clan_of(cq->name) != 0)
            {
                loopvrev(rpg_claninvites) if(!strcmp(rpg_claninvites[i].target, cq->name)) rpg_claninvites.remove(i);
                rpg_claninvite_sync(cq);
                rpg_qtoast(cq, false, "You are already in a clan.");
                return true;
            }
            loopv(rpg_claninvites) if(!strcmp(rpg_claninvites[i].target, cq->name))
            {
                int id = rpg_claninvites[i].clan_id;
                rpg_claninvites.remove(i);
                rpg_claninvite_sync(cq); // window clears on accept (Dec 29)
                if(!rpg::clan_addmember(id, cq->name, rpg::CLAN_RANK_MEMBER)) { rpg_qtoast(cq, false, "Could not join (already in a clan?)."); return true; }
                string cname, ctag; rpg::clan_info(id, cname, ctag, NULL);
                rpg::clan_log(id, cq->name, "joined", ""); // .148 log
                defformatstring(m)("%s joined the clan.", cq->name);
                rpg_clan_broadcast(id, m);
                defformatstring(w)("Welcome to %s [%s]!", cname, ctag); rpg_qtoast(cq, true, w);
                rpg_syncclan(cq);
                return true;
            }
            rpg_qtoast(cq, false, "No pending clan invite.");
            return true;
        }
        // ---- /clandecline ----
        if(!strcmp(cmd, "/clandecline"))
        {
            loopv(rpg_claninvites) if(!strcmp(rpg_claninvites[i].target, cq->name))
            {
                clientinfo *inv = rpg_findclient(rpg_claninvites[i].inviter);
                rpg_claninvites.remove(i);
                rpg_claninvite_sync(cq); // window clears on decline (Dec 29)
                if(inv) { defformatstring(m)("%s declined your clan invite.", cq->name); rpg_qtoast(inv, false, m); }
                rpg_qtoast(cq, true, "Invite declined.");
                return true;
            }
            rpg_qtoast(cq, false, "No pending clan invite.");
            return true;
        }
        // ---- /clanleave ----
        if(!strcmp(cmd, "/clanleave"))
        {
            int id = rpg::clan_of(cq->name);
            if(id <= 0) { rpg_qtoast(cq, false, "You are not in a clan."); return true; }
            int rk = rpg::clan_rank(cq->name);
            if(rk == rpg::CLAN_RANK_LEADER) { rpg_qtoast(cq, false, "Leaders cannot leave — /clandisband or promote someone first."); return true; }
            rpg::clan_removemember(cq->name);
            rpg::clan_log(id, cq->name, "left", ""); // .148 log
            defformatstring(m)("%s left the clan.", cq->name);
            rpg_clan_broadcast(id, m);
            rpg_qtoast(cq, true, "You left the clan.");
            rpg_syncclan(cq);
            return true;
        }
        // ---- /clankick ----
        if(!strcmp(cmd, "/clankick"))
        {
            if(!args[0]) { rpg_qtoast(cq, false, "Usage: /clankick <name>"); return true; }
            int id = rpg::clan_of(cq->name);
            if(id <= 0) { rpg_qtoast(cq, false, "You are not in a clan."); return true; }
            int rk = rpg::clan_rank(cq->name);
            // .148: kick is a privilege + a rank-hierarchy rule (kicker must
            // outrank the target), not a fixed Leader/Officer check.
            if(!rpg::clan_haspriv(cq->name, rpg::CLAN_PRIV_KICK)) { rpg_qtoast(cq, false, "Your rank cannot kick."); return true; }
            if(rpg::clan_of(args) != id) { rpg_qtoast(cq, false, "They are not in your clan."); return true; }
            int trk = rpg::clan_rank(args);
            if(trk == rpg::CLAN_RANK_LEADER) { rpg_qtoast(cq, false, "You cannot kick the Leader."); return true; }
            if(rk >= trk) { rpg_qtoast(cq, false, "You can only kick members below your rank."); return true; }
            rpg::clan_removemember(args);
            rpg::clan_log(id, cq->name, "kicked", args); // .148 log
            defformatstring(m)("%s was kicked from the clan.", args);
            rpg_clan_broadcast(id, m);
            clientinfo *t = rpg_findclient(args);
            rpg_toast(cq, true, m);
            if(t) { rpg_qtoast(t, false, "You were kicked from the clan."); rpg_syncclan(t); }
            return true;
        }
        // ---- /clanpromote /clandemote ----
        if(!strcmp(cmd, "/clanpromote") || !strcmp(cmd, "/clandemote"))
        {
            if(!args[0]) { rpg_qtoast(cq, false, "Usage: /clanpromote|/clandemote <name>"); return true; }
            int id = rpg::clan_of(cq->name);
            if(id <= 0) { rpg_qtoast(cq, false, "You are not in a clan."); return true; }
            // .148: promote/demote is a privilege + hierarchy, not leader-
            // only. The promoter must outrank the target, and the new rank
            // must stay below the promoter (at most 1 rank below them) and
            // never reach Leader (rank 0).
            int rk = rpg::clan_rank(cq->name);
            if(!rpg::clan_haspriv(cq->name, rpg::CLAN_PRIV_PROMOTE)) { rpg_qtoast(cq, false, "Your rank cannot change ranks."); return true; }
            if(rpg::clan_of(args) != id) { rpg_qtoast(cq, false, "They are not in your clan."); return true; }
            if(!strcmp(args, cq->name)) { rpg_qtoast(cq, false, "You cannot change your own rank."); return true; }
            int trk = rpg::clan_rank(args);
            if(trk <= rk) { rpg_qtoast(cq, false, "You can only change members below your rank."); return true; }
            int nrk = !strcmp(cmd, "/clanpromote") ? trk - 1 : trk + 1;
            if(nrk < 1 || nrk <= rk || nrk >= rpg::clan_rankcount(id)) { rpg_qtoast(cq, false, "Nothing to do (already at that rank, or cannot promote that high)."); return true; }
            rpg::clan_setrank(args, nrk);
            rpg::clan_log(id, cq->name, !strcmp(cmd, "/clanpromote") ? "promoted" : "demoted", args); // .148 log
            char rn[32];
            if(!rpg::clan_rankname(id, nrk, rn, sizeof(rn))) copystring(rn, "Member", sizeof(rn));
            defformatstring(m)("%s is now %s.", args, rn);
            rpg_clan_broadcast(id, m);
            rpg_toast(cq, true, m);
            clientinfo *t = rpg_findclient(args);
            if(t) { rpg_toast(t, true, m); rpg_syncclan(t); }
            return true;
        }
        // ---- /clandisband ----
        if(!strcmp(cmd, "/clandisband"))
        {
            int id = rpg::clan_of(cq->name);
            if(id <= 0) { rpg_qtoast(cq, false, "You are not in a clan."); return true; }
            if(rpg::clan_rank(cq->name) != rpg::CLAN_RANK_LEADER) { rpg_qtoast(cq, false, "Only the Leader can disband."); return true; }
            if(strcmp(args, "confirm")) { rpg_qtoast(cq, false, "Disband the clan? Type /clandisband confirm."); return true; }
            string cname; rpg::clan_info(id, cname, NULL, NULL);
            rpg::clan_log(id, cq->name, "disbanded the clan", ""); // .148 log (before the wipe)
            // notify online members first, then wipe
            char names[32][64]; int n = rpg::clan_memberlist(id, names, NULL, 32);
            loopi(n) { clientinfo *m = rpg_findclient(names[i]); if(m) { rpg_qtoast(m, false, "The clan has been disbanded."); rpg_syncclan(m); } }
            // drop pending invites and clear their prompt windows
            loopvrev(rpg_claninvites) if(rpg_claninvites[i].clan_id == id)
            {
                string target; copystring(target, rpg_claninvites[i].target);
                rpg_claninvites.remove(i);
                clientinfo *t = rpg_findclient(target);
                if(t) { rpg_qtoast(t, false, "That clan has been disbanded."); rpg_claninvite_sync(t); }
            }
            rpg::clan_disband(id);
            conoutf("rpg: clan '%s' disbanded by %s", cname, cq->name);
            return true;
        }
        // ---- /clanroster ----
        if(!strcmp(cmd, "/clanroster") || !strcmp(cmd, "/clan"))
        {
            rpg_clan_roster(cq);
            return true;
        }
        // ---- social window v1 (.148): friends ----
        if(!strcmp(cmd, "/friendadd"))
        {
            if(!args[0]) { rpg_qtoast(cq, false, "Usage: /friendadd <name>"); return true; }
            // Dec 15: resolve to the real character (any case) or
            // reject; never store a mistyped dead entry again.
            string canon;
            if(!rpg_resolvename(args, canon, sizeof(canon))) { defformatstring(m)("No character named '%s'.", args); rpg_qtoast(cq, false, m); return true; }
            if(!strcmp(canon, cq->name)) { rpg_qtoast(cq, false, "You can't add yourself as a friend."); return true; }
            if(rpg::friend_is(cq->name, canon)) { rpg_qtoast(cq, false, "They are already on your friends list."); return true; }
            if(!rpg::friend_add(cq->name, canon)) { rpg_qtoast(cq, false, "Could not add them."); return true; }
            defformatstring(m)("%s added to your friends list.", canon); rpg_qtoast(cq, true, m);
            return true;
        }
        if(!strcmp(cmd, "/friendremove"))
        {
            if(!args[0]) { rpg_qtoast(cq, false, "Usage: /friendremove <name>"); return true; }
            string canon;
            bool resolved = rpg_resolvename(args, canon, sizeof(canon));
            // Fall back to the raw typed name so pre-fix dead rows
            // can still be removed exactly as stored.
            if(!rpg::friend_remove(cq->name, resolved ? canon : args)) { rpg_qtoast(cq, false, "They are not on your friends list."); return true; }
            defformatstring(m)("%s removed from your friends list.", resolved ? canon : args); rpg_qtoast(cq, true, m);
            return true;
        }
        if(!strcmp(cmd, "/friends"))
        {
            char names[64][64];
            int n = rpg::friend_list(cq->name, names, 64);
            if(n <= 0) { rpg_qmsg(cq, "Your friends list is empty."); return true; }
            rpg_qmsg(cq, "Friends:");
            loopi(n)
            {
                bool online = rpg_findclient(names[i]) != NULL;
                defformatstring(ml)("  %s (%s)", names[i], online ? "online" : "offline");
                rpg_qmsg(cq, ml);
            }
            return true;
        }
        // ---- /who: online-player list (chat fallback for the Who tab) ----
        if(!strcmp(cmd, "/who"))
        {
            int shown = 0;
            loopv(clients)
            {
                clientinfo *m = clients[i];
                if(!m || m->connectionState != CONNECTION_STATE_CONNECTED) continue;
                if(m->state.ai.type != ai::AI_TYPE_NONE) continue; // bots are not players
                if(!soc_contains_ci(smapname, args)) continue;
                int level = 1;
                char cls[32];
                if(!rpg::classforname(m->name, cls, sizeof(cls))) copystring(cls, "—", sizeof(cls));
                // level comes from the character row; bots never reach here.
                int ls = 0;
                rpg::charinfo(m->name, &level, NULL, 0, NULL, 0, &ls);
                defformatstring(ml)("  %s — Lvl %d %s (%s)", m->name, level, cls, smapname);
                rpg_qmsg(cq, ml);
                shown++;
            }
            if(!shown) rpg_qmsg(cq, "Nobody online matches that.");
            return true;
        }
        // ---- social window v1 (.148): member notes ----
        if(!strcmp(cmd, "/clannote") || !strcmp(cmd, "/clanonote"))
        {
            bool officer = !strcmp(cmd, "/clanonote");
            const char *sp2 = strchr(args, ' ');
            if(!sp2 || !sp2[1]) { rpg_qtoast(cq, false, officer ? "Usage: /clanonote <name> <text>" : "Usage: /clannote <name> <text>"); return true; }
            string target; copystring(target, args, min(int(sp2 - args) + 1, (int)sizeof(target)));
            int id = rpg::clan_of(cq->name);
            if(id <= 0) { rpg_qtoast(cq, false, "You are not in a clan."); return true; }
            int priv = officer ? rpg::CLAN_PRIV_ONOTE : rpg::CLAN_PRIV_NOTE;
            if(!rpg::clan_haspriv(cq->name, priv)) { rpg_qtoast(cq, false, officer ? "Your rank cannot edit officer notes." : "Your rank cannot edit notes."); return true; }
            if(rpg::clan_of(target) != id) { rpg_qtoast(cq, false, "They are not in your clan."); return true; }
            if(!rpg::clan_setnote(target, sp2 + 1, officer)) { rpg_qtoast(cq, false, "Could not set that note."); return true; }
            defformatstring(m)("%s note for %s set.", officer ? "Officer" : "Public", target); rpg_qtoast(cq, true, m);
            return true;
        }
        // ---- social window v1 (.148): MOTD + clan information ----
        if(!strcmp(cmd, "/clanmotd"))
        {
            int id = rpg::clan_of(cq->name);
            if(id <= 0) { rpg_qtoast(cq, false, "You are not in a clan."); return true; }
            if(!rpg::clan_haspriv(cq->name, rpg::CLAN_PRIV_MOTD)) { rpg_qtoast(cq, false, "Your rank cannot set the message of the day."); return true; }
            if(!args[0]) { rpg_qtoast(cq, false, "Usage: /clanmotd <text>"); return true; }
            if(!rpg::clan_setmotd(id, args)) { rpg_qtoast(cq, false, "Could not set the message of the day."); return true; }
            rpg_qtoast(cq, true, "Message of the day set.");
            return true;
        }
        if(!strcmp(cmd, "/claninfo"))
        {
            int id = rpg::clan_of(cq->name);
            if(id <= 0) { rpg_qtoast(cq, false, "You are not in a clan."); return true; }
            if(!rpg::clan_haspriv(cq->name, rpg::CLAN_PRIV_INFO)) { rpg_qtoast(cq, false, "Your rank cannot modify clan information."); return true; }
            if(!args[0]) { rpg_qtoast(cq, false, "Usage: /claninfo <text>"); return true; }
            if(!rpg::clan_setinfo(id, args)) { rpg_qtoast(cq, false, "Could not set the clan information."); return true; }
            rpg_qtoast(cq, true, "Clan information set.");
            return true;
        }
        // ---- social window v1 (.148): action log ----
        if(!strcmp(cmd, "/clanlog"))
        {
            int id = rpg::clan_of(cq->name);
            if(id <= 0) { rpg_qmsg(cq, "You are not in a clan."); return true; }
            char lines[30][256];
            int n = rpg::clan_loglist(id, lines, 30);
            if(n <= 0) { rpg_qmsg(cq, "No clan activity yet."); return true; }
            rpg_qmsg(cq, "Clan log:");
            loopi(n)
            {
                char *s1 = strchr(lines[i], '\x1f');
                if(!s1) continue;
                *s1 = '\0';
                char ago[32];
                rpg::fmt_timeago(atoi(lines[i]), ago, sizeof(ago));
                defformatstring(ml)("  [%s] %s", ago, s1 + 1);
                // s1+1 holds "actor\x1faction\x1ftarget" — flatten the
                // separators for the chat line.
                loopj((int)strlen(ml)) if(ml[j] == '\x1f') ml[j] = ' ';
                rpg_qmsg(cq, ml);
            }
            return true;
        }
        // ---- social window v1 (.148): rank management ----
        if(!strcmp(cmd, "/clanrankadd"))
        {
            int id = rpg::clan_of(cq->name);
            if(id <= 0) { rpg_qtoast(cq, false, "You are not in a clan."); return true; }
            if(!rpg::clan_haspriv(cq->name, rpg::CLAN_PRIV_CONTROL)) { rpg_qtoast(cq, false, "Your rank cannot edit ranks."); return true; }
            if(!rpg::clan_rankadd(id, args[0] ? args : NULL)) { rpg_qtoast(cq, false, "Could not add a rank (max 8, or bad name)."); return true; }
            char rn[32];
            rpg::clan_rankname(id, rpg::clan_rankcount(id) - 1, rn, sizeof(rn));
            rpg::clan_log(id, cq->name, "added rank", rn);
            defformatstring(m)("Rank '%s' added.", rn); rpg_qtoast(cq, true, m);
            return true;
        }
        if(!strcmp(cmd, "/clanrankdel"))
        {
            int id = rpg::clan_of(cq->name);
            if(id <= 0) { rpg_qtoast(cq, false, "You are not in a clan."); return true; }
            if(!rpg::clan_haspriv(cq->name, rpg::CLAN_PRIV_CONTROL)) { rpg_qtoast(cq, false, "Your rank cannot edit ranks."); return true; }
            char rn[32];
            int n = rpg::clan_rankcount(id);
            if(n <= 2) { rpg_qtoast(cq, false, "The lowest rank cannot be removed."); return true; }
            if(!rpg::clan_rankname(id, n - 1, rn, sizeof(rn))) { rpg_qtoast(cq, false, "Could not read the lowest rank."); return true; }
            if(!rpg::clan_rankdel(id)) { rpg_qtoast(cq, false, "Could not remove that rank (members still hold it — demote them first)."); return true; }
            rpg::clan_log(id, cq->name, "removed rank", rn);
            defformatstring(m)("Rank '%s' removed.", rn); rpg_qtoast(cq, true, m);
            return true;
        }
        if(!strcmp(cmd, "/clanrankname"))
        {
            const char *sp2 = strchr(args, ' ');
            if(!sp2 || !sp2[1]) { rpg_qtoast(cq, false, "Usage: /clanrankname <rank#> <new name>"); return true; }
            int id = rpg::clan_of(cq->name);
            if(id <= 0) { rpg_qtoast(cq, false, "You are not in a clan."); return true; }
            if(!rpg::clan_haspriv(cq->name, rpg::CLAN_PRIV_CONTROL)) { rpg_qtoast(cq, false, "Your rank cannot edit ranks."); return true; }
            int rk = atoi(args);
            if(rk < 0 || rk >= rpg::clan_rankcount(id)) { rpg_qtoast(cq, false, "No such rank."); return true; }
            if(!rpg::clan_setrankname(id, rk, sp2 + 1)) { rpg_qtoast(cq, false, "Could not rename that rank (2-16 chars)."); return true; }
            rpg::clan_log(id, cq->name, "renamed rank", sp2 + 1);
            defformatstring(m)("Rank %d is now '%s'.", rk, sp2 + 1); rpg_qtoast(cq, true, m);
            return true;
        }
        if(!strcmp(cmd, "/clanrankpriv"))
        {
            // /clanrankpriv <rank#> <priv> <0|1> — priv is a name or a bit.
            string a1, a2, a3;
            const char *sp2 = strchr(args, ' ');
            if(!sp2) { rpg_qtoast(cq, false, "Usage: /clanrankpriv <rank#> <priv> <0|1>  (invite kick promote motd note onote info control chat)"); return true; }
            copystring(a1, args, min(int(sp2 - args) + 1, (int)sizeof(a1)));
            const char *sp3 = strchr(sp2 + 1, ' ');
            if(!sp3 || !sp3[1]) { rpg_qtoast(cq, false, "Usage: /clanrankpriv <rank#> <priv> <0|1>"); return true; }
            copystring(a2, sp2 + 1, min(int(sp3 - (sp2 + 1)) + 1, (int)sizeof(a2)));
            copystring(a3, sp3 + 1);
            int id = rpg::clan_of(cq->name);
            if(id <= 0) { rpg_qtoast(cq, false, "You are not in a clan."); return true; }
            if(!rpg::clan_haspriv(cq->name, rpg::CLAN_PRIV_CONTROL)) { rpg_qtoast(cq, false, "Your rank cannot edit ranks."); return true; }
            int rk = atoi(a1);
            if(rk <= 0 || rk >= rpg::clan_rankcount(id)) { rpg_qtoast(cq, false, "No such rank (the Leader's privileges are always all on)."); return true; }
            int bit = 0;
            if(!strcmp(a2, "invite")) bit = rpg::CLAN_PRIV_INVITE;
            else if(!strcmp(a2, "kick")) bit = rpg::CLAN_PRIV_KICK;
            else if(!strcmp(a2, "promote")) bit = rpg::CLAN_PRIV_PROMOTE;
            else if(!strcmp(a2, "motd")) bit = rpg::CLAN_PRIV_MOTD;
            else if(!strcmp(a2, "note")) bit = rpg::CLAN_PRIV_NOTE;
            else if(!strcmp(a2, "onote")) bit = rpg::CLAN_PRIV_ONOTE;
            else if(!strcmp(a2, "info")) bit = rpg::CLAN_PRIV_INFO;
            else if(!strcmp(a2, "control")) bit = rpg::CLAN_PRIV_CONTROL;
            else if(!strcmp(a2, "chat")) bit = rpg::CLAN_PRIV_CHAT;
            else bit = atoi(a2);
            if(bit <= 0) { rpg_qtoast(cq, false, "Unknown privilege (invite kick promote motd note onote info control chat)."); return true; }
            if(!rpg::clan_setrankpriv(id, rk, bit, atoi(a3) != 0)) { rpg_qtoast(cq, false, "Could not set that privilege."); return true; }
            defformatstring(m)("Rank %d: %s %s.", rk, a2, atoi(a3) ? "on" : "off"); rpg_qtoast(cq, true, m);
            return true;
        }
        // ---- /mute ----
        if(!strcmp(cmd, "/mute"))
        {
            if(!args[0]) { rpg_qtoast(cq, false, "Usage: /mute <name> (toggles)"); return true; }
            if(!strcmp(args, cq->name)) { rpg_qtoast(cq, false, "You can't mute yourself."); return true; }
            bool now = rpg::togglemute(cq->name, args);
            defformatstring(m)("%s %s.", args, now ? "muted — their World/Clan lines will no longer reach you" : "unmuted");
            rpg_qtoast(cq, true, m);
            return true;
        }
        // ---- /block ----
        if(!strcmp(cmd, "/block"))
        {
            if(!args[0]) { rpg_qtoast(cq, false, "Usage: /block <name> (toggles; block = mute + no party invites)"); return true; }
            if(!strcmp(args, cq->name)) { rpg_qtoast(cq, false, "You can't block yourself."); return true; }
            bool now = rpg::toggleblock(cq->name, args);
            // block implies mute: enabling a block ensures the mute is on too;
            // removing a block leaves the mute list untouched.
            if(now && !rpg::ismuted(cq->name, args)) rpg::togglemute(cq->name, args);
            defformatstring(m)("%s %s.", args, now ? "blocked — muted and cannot party-invite you" : "unblocked");
            rpg_qtoast(cq, true, m);
            return true;
        }
        // ---- /report ----
        if(!strcmp(cmd, "/report"))
        {
            if(!args[0]) { rpg_qtoast(cq, false, "Usage: /report <name> [reason]"); return true; }
            string target, reason;
            const char *rsp = strchr(args, ' ');
            if(rsp) { copystring(target, args, min(int(rsp - args) + 1, (int)sizeof(target))); copystring(reason, rsp + 1); }
            else { copystring(target, args); reason[0] = '\0'; }
            // server log (stdout + logfile via conoutf)
            if(reason[0]) conoutf("rpg: REPORT by %s against %s: %s", cq->name, target, reason);
            else conoutf("rpg: REPORT by %s against %s (no reason given)", cq->name, target);
            defformatstring(m)("Report against %s logged. Thank you.", target);
            rpg_qtoast(cq, true, m);
            return true;
        }
        defformatstring(m)("Unknown command '%s'. (/phelp for the list)", cmd);
        rpg_qmsg(cq, m);
        return true;
    }


    // --- RPG: mob behaviour tracking for the quest champion (Oct 20) ---
    // The champion is not an ambient-table mob, so its home/full-HP and
    // engagement live here; rpg_behaviortick() applies the same leash +
    // reset rules to it as to the ambient spawns.
    static void rpg_sendmobhome(clientinfo *mi, const vec &home)
    {
        // N_SPAWNSTATE carries no position: clients park remote ents at
        // a player spawn, and the OWNING client then simulates the mob
        // from there (the spawn-convergence bug, Oct 20). Broadcast the
        // anchor so every client - above all the owner - places and
        // holds the mob at its spawn point. Additive; stock modes never
        // send this.
        sendfnear(mi->state.o, RPG_NEAR_RADIUS, 1, -1, "ri5", N_RPG_MOBHOME, mi->clientnum, (int)home.x, (int)home.y, (int)home.z);
        // MOBHOME direct delivery (Nov 28): the radius send above only
        // reaches clients within 100u of the mob, so a distant owner
        // never learns the anchor and the mob parks at a player spawn
        // ~1000u from home, unkillable behind the legitimate leash
        // reset. Deliver the anchor to the owner directly as well; the
        // client handler is idempotent, so an owner already in range
        // harmlessly receives it twice. ownernum is assigned at addai
        // time (findaiclient), so it is valid at every call site; the
        // >= 0 guard covers the ownerless case.
        if(mi->ownernum >= 0) sendf(mi->ownernum, 1, "ri5", N_RPG_MOBHOME, mi->clientnum, (int)home.x, (int)home.y, (int)home.z);
    }

    static vec rpg_champhome(0, 0, 0);
    static int rpg_champfullhp = 0;
    static int rpg_champfoe = -1;
    static int rpg_champlfight = 0;
    static bool rpg_champengaged = false;

    static void rpg_spawnchampion(clientinfo *cq)
    {
        // reuse the live champion if there is one (e.g. player relogged mid-quest)
        int ccn = rpg::championcn();
        if(ccn >= 0)
        {
            loopv(clients)
                if(clients[i]->clientnum == ccn && clients[i]->botgeneration == rpg::championgen() &&
                   clients[i]->state.state == CS_ALIVE &&
                   clients[i]->state.ai.type == ai::AI_TYPE_MONSTER) return;
            rpg::clearchampioncn();
        }
        clientinfo *mi = aiman::addai(50, -1, ai::AI_TYPE_MONSTER);
        if(!mi) { rpg_qmsg(cq, "Elder Maren: ...the champion does not answer. (no AI slot)"); return; }
        int champtype = monster::getRandomType();
        makeInfected(mi, champtype, false);
        copystring(mi->name, "Rotting Champion", MAXNAMELEN+1);
        mi->state.state = CS_ALIVE;
        aiman::reinitai(mi);
        // champion tuning: 300 HP (Dec 27, was 400; roughly 1.7x a normal
        // zombie) and its bite is halved in the damage path below, so the
        // level 6 character the authored chain produces (180 HP, ~32 DPS
        // measured) wins in ~9-10s ending near half health unarmored,
        // with tunic/potion as margin instead of a requirement.
        // NOTE: spawnstate() inside sendspawn() resets HP to the zombie type
        // base (180); rpg_applyspawnhealth() re-applies the 300 below, once
        // the champion is registered (setchampioncn, before sendspawn).
        mi->state.maxhealth = mi->state.health = 300;
        const rpg::npcdef *nd = rpg::npcat(0);
        // Nov 29 (playtest): Maren's z is GROUND level, but a mob's origin
        // sits at ground + eyeheight. Spawning at nd->z buried the champion
        // ~15u in the floor, so the physics ejected it downward and it fell
        // through the world and died unseen — the same "feet embedded" bug
        // the ambient spawn table had on Nov 18. Raise the spawn by the
        // rolled type's eyeheight (+2u margin, same as the MOBHOME place).
        if(nd) mi->state.o = vec(nd->x + 8.0f, nd->y + 8.0f, nd->z + monster::getMonsterType(champtype).modelInfo.eyeheight + 2.0f);
        else mi->state.o = cq->state.o;
        rpg::setchampioncn(mi->clientnum, mi->botgeneration);
        extern void sendspawn(clientinfo *ci);
        sendspawn(mi);
        // mob behaviour (Oct 20): anchor the champion where it rose and
        // remember its real full HP from the settled spawn pipeline.
        rpg_sendmobhome(mi, mi->state.o);
        rpg_champhome = mi->state.o;
        rpg_champfullhp = mi->state.maxhealth;
        rpg_champengaged = false; rpg_champfoe = -1; rpg_champlfight = 0;
        rpg_qmsg(cq, "The Rotting Champion has risen near the village!");
        conoutf("rpg: quest champion spawned for '%s' (hp 300)", cq->name);
    }

    // --- RPG: Shattered Shield ambient monster spawns (world map rpg_01) ---
    // Server-authoritative: the server owns one AI monster per spawn point and
    // respawns it on a timer after death. Dead monsters are respawned IN PLACE
    // (same AI slot) so bot slots never leak (MAXBOTS = 32); if a slot was
    // reaped (owner left, map changed) the spawner falls back to a fresh one.
    #define RPG_AMBIENT_RESPAWN_MS 60000
    // Z safety net (Nov 28, Claude plan item 4): a mob whose z drops well
    // below its anchor fell through the terrain. Evidence: Oct 21, an imp
    // fell 68u through terrain (invisible); Nov 18, feet 4-8u embedded also
    // fell through and the mob died every ~64s. Legit roam stays within a
    // few units of the anchor (MOB_ROAM_RADIUS is 12u, ground near the
    // anchors is flat), so 25u below the anchor can only be a fall, with
    // margin on both sides. Rescue throttled per point so a bad anchor
    // cannot spam the log.
    // CONVENTION (Dec 11, forest giants): the anchor z is an EYE-level
    // value (ground + eyeheight - 2; placement adds the +2 back), but
    // the server's state.o.z is a FEET value - N_POS is sent as
    // o.z - eyeheight (client.cpp sendposition) and stored raw here.
    // Comparing feet against the eye anchor made every giant (eyeheight
    // 50) read as 48u fallen while standing correctly on the ground
    // (feet 2128, anchor 2176), so the net teleported all four home
    // every 5s forever. Small mobs never tripped it only because their
    // eyeheight (13-14) is under the 25u drop. The check below converts
    // the anchor to expected feet first.
    #define RPG_ZSAFETY_DROP 25.0f
    #define RPG_ZSAFETY_RETRY_MS 5000
    struct rpg_ambientrec { int clientnum; int generation; int nextrespawn; int lastfight; int foecn; int fullhp; bool engaged; int lastzsafety; };
    static vector<rpg_ambientrec> rpg_ambients;
    static string rpg_ambientmap;

    static int rpg_resolvespawntype(const char *type)
    {
        // Named bestiary types ("imp", "puglin") resolve by their class name
        // in the monster table. "zombie" (or anything unmatched) keeps the
        // original behavior: a random zombie variant. The named types carry
        // freq 0 in monster.cpp, so they never leak into that random pool;
        // they spawn only where the RPG spawn table names them.
        if(type && type[0])
        {
            loopi(monster::NUMMONSTERTYPES)
                if(!strcmp(monster::getMonsterType(i).classInfo.name, type)) return i;
        }
        return monster::getRandomType();
    }

    static clientinfo *rpg_findambientcn(int cn)
    {
        loopv(clients) if(clients[i]->clientnum == cn) return clients[i];
        return NULL;
    }

    // MMO ambient fix (Nov 28): a record binds to its monster by (clientnum,
    // generation), not clientnum alone. Bot slots recycle lowest-first
    // (aiman::findFreeCn), so after a changemap or a reap the same clientnum
    // can hold a different monster; the generation is stamped fresh on every
    // addai and never reused, so a stale record can never match a new occupant.
    static clientinfo *rpg_ambientmob(rpg_ambientrec &rec)
    {
        if(rec.clientnum < 0) return NULL;
        clientinfo *mi = rpg_findambientcn(rec.clientnum);
        if(!mi || mi->botgeneration != rec.generation) return NULL;
        return mi;
    }

    static bool rpg_ambientalive(rpg_ambientrec &rec)
    {
        clientinfo *mi = rpg_ambientmob(rec);
        return mi && mi->state.ai.type == ai::AI_TYPE_MONSTER && mi->state.state == CS_ALIVE;
    }

    static void rpg_spawnsingleambient(int idx)
    {
        const rpg::spawndef *sp = rpg::spawnpoint(idx);
        if(!sp) return;
        clientinfo *mi = aiman::addai(50, -1, ai::AI_TYPE_MONSTER);
        if(!mi) { diaglog("rpg: ambient spawn %d (%s): no free AI slot", idx, sp->area); return; }
        int mtype = rpg_resolvespawntype(sp->type);
        makeInfected(mi, mtype, false);
        copystring(mi->name, monster::getMonsterType(mtype).classInfo.name, MAXNAMELEN+1);
        mi->state.state = CS_ALIVE;
        aiman::reinitai(mi); // N_INITAI broadcast (reassign wipes position to sentinel)
        mi->state.o = vec(sp->x, sp->y, sp->z + 2.0f);
        extern void sendspawn(clientinfo *ci);
        sendspawn(mi); // spawnstate resets HP to the type default (180 for zombies)
        rpg_ambients[idx].clientnum = mi->clientnum;
        rpg_ambients[idx].generation = mi->botgeneration;
        rpg_ambients[idx].nextrespawn = 0;
        rpg_sendmobhome(mi, vec(sp->x, sp->y, sp->z));
        rpg_ambients[idx].fullhp = mi->state.maxhealth; // settled by sendspawn (type HP)
        rpg_ambients[idx].engaged = false; rpg_ambients[idx].foecn = -1;
        diaglog("rpg: ambient spawn %d (%s): '%s' at (%.0f, %.0f, %.0f)", idx, sp->area, mi->name, sp->x, sp->y, sp->z);
    }

    static void rpg_respawnsingleambient(int idx)
    {
        const rpg::spawndef *sp = rpg::spawnpoint(idx);
        clientinfo *mi = rpg_ambientmob(rpg_ambients[idx]);
        if(!mi || mi->state.ai.type != ai::AI_TYPE_MONSTER || mi->ownernum < 0)
        {
            // slot was reaped (owner left, map changed): fresh spawn instead
            rpg_ambients[idx].clientnum = -1;
            rpg_spawnsingleambient(idx);
            return;
        }
        mi->state.state = CS_ALIVE;
        mi->aireinit = 2;
        aiman::reinitai(mi); // N_INITAI broadcast (reassign wipes position to sentinel)
        mi->state.o = vec(sp->x, sp->y, sp->z + 2.0f);
        extern void sendspawn(clientinfo *ci);
        sendspawn(mi);
        rpg_ambients[idx].nextrespawn = 0;
        rpg_sendmobhome(mi, vec(sp->x, sp->y, sp->z));
        rpg_ambients[idx].fullhp = mi->state.maxhealth;
        rpg_ambients[idx].engaged = false; rpg_ambients[idx].foecn = -1;
        diaglog("rpg: ambient spawn %d (%s): respawned '%s'", idx, sp->area, mi->name);
    }

    // MMO ambient fix (Nov 28): changemap wipes every bot — aiman::resetai
    // deletes monsters without re-adding them — so drop the tracking too.
    // The next rpg_ambienttick re-arms and spawns fresh immediately; without
    // this the records keep dead clientnums (rpg_ambientmap already matches
    // on a same-map reload, so the tick's re-arm branch never fires) and the
    // next spawn into a recycled slot inherits a stale record.
    static void rpg_clearambients()
    {
        rpg_ambientmap[0] = '\0';
        rpg_ambients.shrink(0);
    }

    void rpg_ambienttick()
    {
        // Only the world map gets ambient spawns (krpg is the PvP battleground).
        if(strcmp(smapname, "rpg_01"))
        {
            if(rpg_ambientmap[0]) { rpg_ambientmap[0] = '\0'; rpg_ambients.shrink(0); }
            return;
        }
        if(strcmp(rpg_ambientmap, smapname))
        {
            // (re)entered the world map: fresh tracking (changemap wiped all AI).
            copystring(rpg_ambientmap, smapname);
            rpg_ambients.shrink(0);
            int n = rpg::spawnpointcount();
            loopi(n) { rpg_ambientrec &r = rpg_ambients.add(); r.clientnum = -1; r.generation = 0; r.nextrespawn = -1; r.lastfight = 0; r.foecn = -1; r.fullhp = 0; r.engaged = false; r.lastzsafety = 0; }
            diaglog("rpg: ambient spawns armed for rpg_01 (%d points)", n);
        }
        // AI slots need an owner: only spawn while a live player is connected
        // (ownerless AI is immediately deleted by reinitai).
        bool haveplayer = false;
        loopv(clients)
        {
            clientinfo *ci = clients[i];
            if(ci->connectionState == CONNECTION_STATE_CONNECTED && ci->state.ai.type == ai::AI_TYPE_NONE && ci->state.state == CS_ALIVE) { haveplayer = true; break; }
        }
        if(!haveplayer) return;
        loopv(rpg_ambients)
        {
            if(rpg_ambientalive(rpg_ambients[i])) continue;
            // WoW method (Nov 18, .142, Notes 240/241): the INITIAL spawn is
            // immediate on map load — nextrespawn < 0 means "never spawned,
            // spawn now", no timer. The 60s respawn timer is DEATH-ONLY: it
            // is set when a mob dies (nextrespawn == 0 -> now + 60s) and only
            // then does the tick wait. This replaces the nextrespawn=1 hack
            // that routed the first spawn through the same timer path.
            if(rpg_ambients[i].nextrespawn < 0)
            {
                if(rpg_ambients[i].clientnum < 0) rpg_spawnsingleambient(i);
                else rpg_respawnsingleambient(i);
                continue;
            }
            if(rpg_ambients[i].nextrespawn == 0)
                rpg_ambients[i].nextrespawn = totalmillis + RPG_AMBIENT_RESPAWN_MS;
            if(totalmillis >= rpg_ambients[i].nextrespawn)
            {
                if(rpg_ambients[i].clientnum < 0) rpg_spawnsingleambient(i);
                else rpg_respawnsingleambient(i);
            }
        }
        // Z safety net (Nov 28, Claude plan item 4): runs over LIVE mobs,
        // not just engaged ones — the fall-through deaths hit idle mobs.
        // A rescue sets the server position and re-sends the MOBHOME, so
        // the owning client snaps its copy back too.
        loopv(rpg_ambients)
        {
            rpg_ambientrec &rec = rpg_ambients[i];
            clientinfo *mi = rpg_ambientmob(rec);
            if(!mi || mi->state.state != CS_ALIVE) continue;
            const rpg::spawndef *sp = rpg::spawnpoint(i);
            if(!sp) continue;
            float eyeheight = monster::getMonsterType(mi->state.getMonsterType()).modelInfo.eyeheight;
            float expectedfeet = sp->z - eyeheight + 2.0f; // anchor is eye-level; state.o.z is feet (see above)
            if(mi->state.o.z < expectedfeet - RPG_ZSAFETY_DROP && totalmillis - rec.lastzsafety > RPG_ZSAFETY_RETRY_MS)
            {
                rec.lastzsafety = totalmillis;
                diaglog("rpg: z safety net: '%s' (spawn %d %s) fell to z %.0f, expected feet %.0f (anchor %.0f) - back home",
                        mi->name, i, sp->area, mi->state.o.z, expectedfeet, sp->z);
                mi->state.o = vec(sp->x, sp->y, sp->z + 2.0f);
                rpg_sendmobhome(mi, vec(sp->x, sp->y, sp->z));
            }
        }
    }


    // --- RPG: Shattered Shield mob behaviour (Phase 1, Dec 16) ---
    // Server side of the behaviour rules. The client AI owns movement
    // and threat (react/aggro/chase/flee/evade, in MonsterAi::rpgthink);
    // the server owns the RESET: once an engaged mob is back inside its
    // roam radius with the fight over — or hopelessly dragged out — the
    // fight is wiped: full health restored through the same reinit +
    // sendspawn pipeline as a respawn, so the owning client restarts
    // the mob fresh at its anchor with threat wiped. Engagement itself
    // is stamped by dodamage (rpg_behaviordamage below).
    static void rpg_behavreset(clientinfo *mi, const vec &home)
    {
        // Mirror of rpg_respawnsingleambient's revive, minus the death:
        // reinit (N_INITAI) + reposition + sendspawn (full type HP, new
        // lifesequence — the owning client reads that as a fresh life).
        mi->state.state = CS_ALIVE;
        mi->aireinit = 2;
        aiman::reinitai(mi);
        mi->state.o = vec(home.x, home.y, home.z + 2.0f);
        extern void sendspawn(clientinfo *ci);
        sendspawn(mi);
        rpg_sendmobhome(mi, home);
    }

    static void rpg_behavfixhp(clientinfo *mi, int fullhp)
    {
        // sendspawn's spawnstate settles health at the TYPE default; a mob
        // whose full HP is per-instance (the 400 HP champion) needs it put
        // back, and every client told. A negative-damage N_DAMAGE is the
        // engine's heal sync: clients set the ent's health from the packet.
        if(fullhp <= 0 || mi->state.health == fullhp) return;
        int heal = fullhp - mi->state.health;
        mi->state.health = mi->state.maxhealth = fullhp;
        sendfnear(mi->state.o, RPG_NEAR_RADIUS, 1, -1, "ri7", N_DAMAGE, mi->clientnum, mi->clientnum, -heal, mi->state.armour, mi->state.health, WEAP_FIST);
    }

    static void rpg_behaviordamage(clientinfo *monster, clientinfo *player)
    {
        if(!monster || !player) return;
        loopv(rpg_ambients) if(rpg_ambients[i].clientnum == monster->clientnum && monster->botgeneration == rpg_ambients[i].generation)
        {
            rpg_ambientrec &rec = rpg_ambients[i];
            rec.engaged = true;
            rec.lastfight = totalmillis;
            rec.foecn = player->clientnum;
            return;
        }
        if(monster->clientnum == rpg::championcn() && monster->botgeneration == rpg::championgen())
        {
            rpg_champengaged = true;
            rpg_champlfight = totalmillis;
            rpg_champfoe = player->clientnum;
        }
    }

    // Phase 1: is this mob evading, as far as the server can tell?
    // Engaged + past its per-type leash from home. The owning client
    // uses the same table/line to enter EVADE, so the two agree.
    static bool rpg_mobevading(clientinfo *monster)
    {
        if(!monster) return false;
        const rpg::MobBehavior &beh = rpg::mobbehavior(monster->state.getMonsterType());
        loopv(rpg_ambients) if(rpg_ambients[i].clientnum == monster->clientnum && monster->botgeneration == rpg_ambients[i].generation)
        {
            if(!rpg_ambients[i].engaged) return false;
            const rpg::spawndef *sp = rpg::spawnpoint(i);
            if(!sp) return false;
            float dhome = vec(monster->state.o.x - sp->x, monster->state.o.y - sp->y, 0).magnitude();
            return dhome > beh.leash;
        }
        if(monster->clientnum == rpg::championcn() && monster->botgeneration == rpg::championgen())
        {
            if(!rpg_champengaged) return false;
            float dhome = vec(monster->state.o.x - rpg_champhome.x, monster->state.o.y - rpg_champhome.y, 0).magnitude();
            return dhome > beh.leash;
        }
        return false;
    }

    // One tracked mob's leash/reset evaluation; clears *engaged on a reset.
    static void rpg_behaveval(clientinfo *mi, const vec &home, int fullhp, int foecn, int lastfight, bool &engaged, const char *label)
    {
        if(!mi || mi->state.ai.type != ai::AI_TYPE_MONSTER || mi->state.state != CS_ALIVE || mi->ownernum < 0) { engaged = false; return; }
        clientinfo *foe = rpg_findambientcn(foecn);
        bool foegone = !foe || foe->state.ai.type != ai::AI_TYPE_NONE || foe->state.state != CS_ALIVE;
        // Horizontal distances only: home z is an eye-level anchor while
        // state.o.z is feet (N_POS convention) - a 3D distance would
        // carry a constant eyeheight bias.
        float dhome = vec(mi->state.o.x - home.x, mi->state.o.y - home.y, 0).magnitude();
        float foedist = foegone ? 1e9f : vec(foe->state.o.x - home.x, foe->state.o.y - home.y, 0).magnitude();
        // Phase 1: mirror the client evade lines from the same per-type
        // table (ambient leash 120 + foe extra 60; giant perimeter 60 +
        // 0 — Phase 0 wrongly gave the giant the ambient backstop). The
        // client enters EVADE first; this is the authority net (+15).
        const rpg::MobBehavior &beh = rpg::mobbehavior(mi->state.getMonsterType());
        const float backstop = beh.leash + 15.0f;
        const float foebackstop = beh.leash + beh.foeextra + 15.0f;
        if(!foegone && (dhome > backstop || foedist > foebackstop))
        {
            rpg_behavreset(mi, home);
            rpg_behavfixhp(mi, fullhp);
            engaged = false;
            conoutf("rpgbehav: %s '%s' leash reset (backstop): mob %.0f / foe %.0f from home", label, mi->name, dhome, foedist);
        }
        else if(dhome <= max(beh.roam, rpg::MOB_ROAM_RADIUS) && totalmillis - lastfight > 5000)
        {
            // Evade/reset completion (Phase 1): the mob is home and no
            // damage has been exchanged for 5s, so the fight is over —
            // wipe it back to a fresh, full-health mob. The old foe-
            // distance condition is dropped: a player camping the spawn
            // must not block the reset forever, and a live fight keeps
            // stamping lastfight with every landed hit either way, so
            // an actively-biting mob at home never resets under a foe.
            rpg_behavreset(mi, home);
            rpg_behavfixhp(mi, fullhp);
            engaged = false;
            conoutf("rpgbehav: %s '%s' reset at home: full hp %d, threat wiped", label, mi->name, fullhp);
        }
        else if(foegone && dhome > rpg::MOB_ROAM_RADIUS && totalmillis - lastfight > 5000)
        {
            // Stranded mid-field with nobody to fight (foe disconnected
            // mid-kite): send it home rather than leaving it drifted.
            rpg_behavreset(mi, home);
            rpg_behavfixhp(mi, fullhp);
            engaged = false;
            conoutf("rpgbehav: %s '%s' reset (stranded, foe gone)", label, mi->name);
        }
    }

    void rpg_behaviortick()
    {
        if(strcmp(smapname, "rpg_01")) return;
        loopv(rpg_ambients)
        {
            rpg_ambientrec &rec = rpg_ambients[i];
            if(!rec.engaged) continue;
            const rpg::spawndef *sp = rpg::spawnpoint(i);
            if(!sp) { rec.engaged = false; continue; }
            rpg_behaveval(rpg_ambientmob(rec), vec(sp->x, sp->y, sp->z), rec.fullhp, rec.foecn, rec.lastfight, rec.engaged, sp->area);
            if(!rec.engaged) rec.foecn = -1;
        }
        if(rpg_champengaged)
        {
            int ccn = rpg::championcn();
            clientinfo *mi = ccn >= 0 ? rpg_findambientcn(ccn) : NULL;
            // Server stability step 2 (Nov 28): a recycled slot holding a
            // different monster must not inherit the champion's leash
            // evaluation — generation mismatch means the champion is gone.
            if(mi && mi->botgeneration != rpg::championgen()) mi = NULL;
            if(!mi) rpg_champengaged = false;
            else
            {
                rpg_behaveval(mi, rpg_champhome, rpg_champfullhp, rpg_champfoe, rpg_champlfight, rpg_champengaged, "champion");
                if(!rpg_champengaged) rpg_champfoe = -1;
            }
        }
    }

    // CLEANUP item 6: Tomas - the errand's delivery target. All validation is
    // server-side like Maren's chain: the tonic is counted and removed here,
    // XP and the reward are granted here, and completion persists through
    // questsetcomplete like any other quest.

    // --- RPG: projectile spells (Oct 21, additive) ---
    // Target-following bolts (RANGED DELIVERY DESIGN v1). Server-authoritative:
    // range + line-of-sight are validated at release inside rpg_cast (shared
    // with instant spells); the bolt then tracks the target's LIVE position
    // each tick. Moving after release does not dodge; the bolt fizzles only
    // if the target dies or disconnects first. Clients render the flight
    // from N_RPG_PROJ / N_RPG_PROJHIT / N_RPG_PROJFIZZLE.
    struct rpg_projectile
    {
        int id;
        int castercn;
        int targetcn;
        int castersession; // MMO hardening (Nov 27): caster session at
        int targetsession; // release; -1 for AI (bots carry no sessionid).
        int castergeneration; // Server stability step 2 (Nov 28): bot
        int targetgeneration; // generation at release. Humans sit at 0;
        // bots are stamped fresh on every addai, so a recycled bot slot
        // inside a projectile's flight window can no longer inherit it.
        int ability;   // ability id, selects the client visual style
        int damage;    // computed at release (base + 2*Knowledge, crit rolled)
        int level;     // caster level snapshot (DoT attr scaling at apply time)
        vec pos;       // current position, world units
        int born;      // totalmillis at spawn (5s safety timeout)
    };
    static vector<rpg_projectile> rpg_projectiles;
    // Vector caps (Nov 28, Claude plan item 6): live projectiles and DoTs
    // were bounded only by the 5s flight timeout / ticksleft. Legit load
    // is far lower — one bolt per cast with ~2s cooldowns, DoTs one per
    // (target, ability) with refresh-in-place — so 256 each leaves huge
    // headroom while bounding memory and tick cost. Excess is dropped
    // with a log line, never a crash.
    static const int RPG_MAX_PROJECTILES = 256;
    static const int RPG_MAX_DOTS = 256;
    static int rpg_projnextid = 1;
    static const float RPG_PROJ_SPEED = 130.0f;  // u/s: 40u range in ~0.3s
    static const float RPG_PROJ_HITDIST = 6.0f;  // torso-proximity hit radius

    // MMO hardening (Nov 27): slots are matched by clientnum only, so a
    // clientnum reused after a disconnect could misroute a projectile or
    // DoT to the new occupant. Null slots are skipped, and a slot whose
    // owner is no longer connected is skipped too. When session >= 0 the
    // slot's human owner must still carry that session: a human
    // reconnect gets a fresh random sessionid (clientconnect), so a
    // reused clientnum never inherits an old projectile or DoT. Bots
    // carry no meaningful sessionid (aiman::addai never assigns one),
    // so the session check is human-only; a bot slot is live iff it is
    // still in clients[], and bots are removed from clients[] on delete.
    // Server stability step 2 (Nov 28): the generation check closes the
    // bot half of that hole — a bot slot recycled inside a projectile's
    // flight window or a DoT's duration no longer inherits it, because
    // the new occupant carries a fresh botgeneration (aiman::addai).
    static clientinfo *rpg_projfind(int cn, bool monsteronly, int session = -1, int generation = -1)
    {
        loopv(clients)
        {
            clientinfo *t = clients[i];
            if(!t || t->clientnum != cn) continue;
            if(t->connectionState != CONNECTION_STATE_CONNECTED) continue;
            if(session >= 0 && t->state.ai.type == ai::AI_TYPE_NONE && t->sessionid != session) return NULL;
            if(generation >= 0 && t->state.ai.type != ai::AI_TYPE_NONE && t->botgeneration != generation) return NULL;
            if(monsteronly && t->state.ai.type != ai::AI_TYPE_MONSTER) return NULL;
            return t;
        }
        return NULL;
    }

    static void rpg_applydot(clientinfo *caster, clientinfo *target, int ability, int level);

    static void rpg_projectiletick()
    {
        if(rpg_projectiles.empty() || !rpg::connected()) return;
        float dt = curtime/1000.0f;
        if(dt <= 0) return;
        // v0.1.47 notes fix 5: in battlegrounds a bolt's target is an
        // enemy player, not a monster; monsteronly would fizzle every BG
        // projectile on the first tick. Same gate as rpg_findtarget.
        bool bg_pvp = rpg::mapactive(smapname) && (m_ctf || m_koth || m_tff);
        loopvrev(rpg_projectiles)
        {
            rpg_projectile &pr = rpg_projectiles[i];
            // DIAGNOSTIC (v0.1.63): tick-entry brackets. The .62 log proved
            // the crash is NOT in the tick's hit branch (zero tick lines
            // fired) — it is somewhere in the per-frame loop after a cast.
            // These two lines prove whether the tick even runs, and whether
            // the target lookup (rpg_projfind, null/session-guarded since
            // the Nov 27 MMO hardening) returns a usable pointer.
            conoutf("rpg: proj tick: enter, proj %d, targetcn %d, castercn %d", pr.id, pr.targetcn, pr.castercn);
            fflush(stdout);
            clientinfo *t = rpg_projfind(pr.targetcn, !bg_pvp, pr.targetsession, pr.targetgeneration);
            if(t) conoutf("rpg: proj tick: lookup done, proj %d, target '%s', state %d, hp %d", pr.id, t->name, t->state.state, t->state.health);
            else conoutf("rpg: proj tick: lookup done, proj %d, target NULL", pr.id);
            fflush(stdout);
            bool gone = !t || t->state.state != CS_ALIVE || t->state.health <= 0;
            bool timeout = totalmillis - pr.born > 5000;
            if(gone || timeout)
            {
                conoutf("rpg: proj tick: fizzle, proj %d", pr.id);
                fflush(stdout);
                sendfnear(pr.pos, RPG_NEAR_RADIUS, 1, -1, "ri2", N_RPG_PROJFIZZLE, pr.id);
                rpg_projectiles.remove(i);
                continue;
            }
            vec top(t->state.o); top.z += 4; // torso height, matches the LoS check
            vec d(top); d.sub(pr.pos);
            float dist = d.magnitude();
            if(dist <= RPG_PROJ_HITDIST)
            {
                clientinfo *caster = rpg_projfind(pr.castercn, false, pr.castersession, pr.castergeneration);
                vec push(t->state.o); push.sub(pr.pos); push.z = 0;
                if(push.squaredlen() > 0.01f) push.normalize();
                int hpbefore = t->state.health;
                // --- RPG: WoW-style attack table (v0.1.146) ---
                // Projectiles roll at ARRIVAL (their damage was stored
                // un-rolled in pr.damage at cast). Same split as rpg_cast:
                // white (Basic Attack + "quick" fillers) one roll, yellow
                // (specials) miss roll, then dodge/parry rolls, then a
                // concurrent block roll for physical attacks and the crit
                // roll. A miss/dodge/parry fizzles the bolt:
                // no dodamage, no DoT, no PROJHIT — the client already
                // renders PROJFIZZLE. The caster is told why there is no
                // damage number (bots' owners get it, as in rpg_cast).
                const rpg::abilitydef &ab = rpg::ability(pr.ability);
                bool projcrit = false, projblocked = false;
                int projoutcome = rpg::ATK_HIT;
                if(rpg::mapactive(smapname))
                {
                    bool iswhite = !strcmp(ab.key, "basicattack") || !strcmp(ab.damagetype, "quick");
                    if(iswhite)
                    {
                        int outdmg = pr.damage;
                        float roll = float(rand()%10000)/100.0f;
                        projoutcome = rpg_atk_rollwhite(caster, t, pr.level, ab.melee, roll, pr.damage, outdmg);
                        pr.damage = outdmg;
                        projcrit = (projoutcome == rpg::ATK_CRIT);
                    }
                    else
                    {
                        float rollmiss = float(rand()%10000)/100.0f;
                        float rolldodge = float(rand()%10000)/100.0f;
                        float rollparry = float(rand()%10000)/100.0f;
                        float rollcrit = float(rand()%10000)/100.0f;
                        float rollblock = float(rand()%10000)/100.0f;
                        bool isphysical = ab.melee || !strcmp(ab.damagetype, "pierce") || !strcmp(ab.damagetype, "poison") || !strcmp(ab.damagetype, "quick");
                        int outdmg = pr.damage;
                        bool projdodged = false, projparried = false;
                        bool hit = rpg_atk_rollyellow(caster, t, pr.level, isphysical, ab.melee, rollmiss, rolldodge, rollparry, rollcrit, rollblock, pr.damage, outdmg, projcrit, projblocked, projdodged, projparried);
                        pr.damage = outdmg;
                        projoutcome = hit ? (projcrit ? rpg::ATK_CRIT : rpg::ATK_HIT) : (projdodged ? rpg::ATK_DODGE : projparried ? rpg::ATK_PARRY : rpg::ATK_MISS);
                    }
                    if(projoutcome == rpg::ATK_MISS || projoutcome == rpg::ATK_DODGE || projoutcome == rpg::ATK_PARRY)
                    {
                        conoutf("rpg: projectile %s %s '%s' (fizzle, no damage)", ab.name, rpg::atkoutcomename(projoutcome), t->name);
                        fflush(stdout);
                        sendfnear(pr.pos, RPG_NEAR_RADIUS, 1, -1, "ri2", N_RPG_PROJFIZZLE, pr.id);
                        if(caster)
                        {
                            int msgcn = caster->state.ai.type != ai::AI_TYPE_NONE ? caster->ownernum : caster->clientnum;
                            if(projoutcome == rpg::ATK_MISS) { defformatstring(msg)("\f2%s \f7misses %s.", ab.name, t->name); sendf(msgcn, 1, "ris", N_SERVMSG, msg); }
                            else if(projoutcome == rpg::ATK_DODGE) { defformatstring(msg)("\f2%s \f7is dodged by %s.", ab.name, t->name); sendf(msgcn, 1, "ris", N_SERVMSG, msg); }
                            else { defformatstring(msg)("\f2%s \f7is parried by %s.", ab.name, t->name); sendf(msgcn, 1, "ris", N_SERVMSG, msg); }
                        }
                        rpg_projectiles.remove(i);
                        continue;
                    }
                }
                // Projectile snapshot (Nov 28, Claude plan item 1): pr is a
                // reference into rpg_projectiles, and dodamage can run death
                // handling that mutates the vector — a reallocation would
                // leave the reference dangling. Same pattern as the DoT
                // tick (Nov 8): snapshot the fields before dodamage, use
                // the snapshot afterwards, and only remove the entry if it
                // is still ours. Snapshot after the attack-table roll, so
                // the rolled damage is what gets reported and applied.
                int projid = pr.id, projtargetcn = pr.targetcn, projcastercn = pr.castercn;
                int projdamage = pr.damage, projability = pr.ability, projlevel = pr.level;
                vec projpos = pr.pos;
                conoutf("rpg: proj tick: pre-dodamage, proj %d, target '%s', castercn %d", projid, t->name, projcastercn);
                fflush(stdout);
                bool projapplied = dodamage(t, caster, projdamage, WEAP_FIST, push, false);
                conoutf("rpg: proj tick: dodamage returned, target '%s' hp %d", t->name, t->state.health);
                if(!projapplied)
                {
                    // Evading (or another gate dropped it): fizzle like a
                    // miss, no hit claim, no floating number, no DoT.
                    conoutf("rpg: projectile %s evaded by '%s' (fizzle, no damage)", ab.name, t->name);
                    fflush(stdout);
                    sendfnear(projpos, RPG_NEAR_RADIUS, 1, -1, "ri2", N_RPG_PROJFIZZLE, projid);
                    if(i < rpg_projectiles.length() && rpg_projectiles[i].id == projid) rpg_projectiles.remove(i);
                    else for(int j = 0; j < rpg_projectiles.length(); j++) if(rpg_projectiles[j].id == projid) { rpg_projectiles.remove(j); break; }
                    continue;
                }
                fflush(stdout);
                conoutf("rpg: proj tick: pre-projhit, proj %d", projid);
                fflush(stdout);
                sendfnear(projpos, RPG_NEAR_RADIUS, 1, -1, "ri4", N_RPG_PROJHIT, projid, projtargetcn, projdamage);
                conoutf("rpg: proj tick: projhit sent, proj %d", projid);
                fflush(stdout);
                // Battlegrounds (v0.1.40): floating damage number, attacker only.
                // FIX (v0.1.62): only send to a HUMAN caster. A bot caster has
                // no screen to show the number on, and its client slot is not
                // a valid send target — sendpacket does clients[n]->type with
                // no bounds check, and a stale bot slot crashed the game here
                // (v0.1.61-test: "pre-floatdmg, castercn 129" then crash).
                // caster comes from rpg_projfind above (NULL when gone).
                conoutf("rpg: proj tick: pre-floatdmg, proj %d, castercn %d", projid, projcastercn);
                fflush(stdout);
                if(caster && caster->state.ai.type == ai::AI_TYPE_NONE) sendf(projcastercn, 1, "ri5", N_RPG_FLOATDMG, projdamage, int(t->state.o.x*DMF), int(t->state.o.y*DMF), int((t->state.o.z+20)*DMF));
                conoutf("rpg: proj tick: floatdmg sent, proj %d", projid);
                fflush(stdout);
                conoutf("rpg: proj tick: pre-ability, proj %d", projid);
                fflush(stdout);
                conoutf("rpg: proj tick: ability ok, proj %d", projid);
                fflush(stdout);
                conoutf("rpg: projectile %s %s '%s' for %d%s%s (%d -> %d hp)",
                        ab.name, projcrit ? "CRIT" : "hits", t->name, projdamage, projoutcome == rpg::ATK_GLANCING ? " GLANCING" : "", projoutcome == rpg::ATK_BLOCK || projblocked ? " BLOCKED" : "", hpbefore, t->state.health);
                fflush(stdout);
                conoutf("rpg: proj tick: pre-applydot, proj %d", projid);
                fflush(stdout);
                rpg_applydot(caster, t, projability, projlevel); // Venom Shot poison
                conoutf("rpg: proj tick: hit done, proj %d", projid);
                fflush(stdout);
                // Only remove the entry if it is still ours at this index:
                // dodamage may have removed or shifted entries, and a blind
                // remove(i) would then delete the wrong projectile. The id
                // search is the fallback for the shifted case.
                if(i < rpg_projectiles.length() && rpg_projectiles[i].id == projid) rpg_projectiles.remove(i);
                else for(int j = 0; j < rpg_projectiles.length(); j++) if(rpg_projectiles[j].id == projid) { rpg_projectiles.remove(j); break; }
                continue;
            }
            d.normalize();
            d.mul(min(dist, RPG_PROJ_SPEED*dt));
            pr.pos.add(d);
        }
    }

    // --- RPG: damage-over-time (v0.1.8, Oct 22; Venom Shot + Rend) ---
    // Server-authoritative DoTs. The server owns the per-target list and
    // ticks it in serverupdate(); damage goes through dodamage() so kills
    // feed the XP hook exactly like direct hits. Re-applying the same
    // ability's DoT to a target REFRESHES it (duration reset, no stacking).
    // Ticks stop when the target dies, disconnects, or the duration ends.
    struct rpg_dot
    {
        int targetcn;
        int casterncn;  // -1 when the caster is gone; dodamage accepts NULL
        int targetsession; // MMO hardening (Nov 27): sessions at apply
        int castersession; // time; -1 for AI (bots carry no sessionid).
        int targetgeneration; // Server stability step 2 (Nov 28): bot
        int castergeneration; // generation at apply (humans sit at 0).
        int ability;    // ability id (logging + refresh matching)
        int tickdmg;    // damage per tick, computed at apply (base + attr)
        int tickms;     // ms between ticks
        int ticksleft;
        int nexttick;   // totalmillis timestamp of the next tick
    };
    static vector<rpg_dot> rpg_dots;

    static void rpg_applydot(clientinfo *caster, clientinfo *target, int ability, int level)
    {
        const rpg::dotdef *dd = rpg::abilitydot(ability);
        if(!dd || !target) return;
        int ticks = dd->durationms / dd->tickms;
        if(ticks < 1) ticks = 1;
        loopv(rpg_dots) if(rpg_dots[i].targetcn == target->clientnum && rpg_dots[i].ability == ability)
        {
            // Refresh: reset the clock, keep the caster/level snapshot.
            // The session snapshots refresh to the live caster/target so
            // a reconnected clientnum does not fizzle a refreshed dot.
            rpg_dots[i].ticksleft = ticks;
            rpg_dots[i].nexttick = totalmillis + dd->tickms;
            rpg_dots[i].targetsession = target->state.ai.type == ai::AI_TYPE_NONE ? target->sessionid : -1;
            rpg_dots[i].castersession = (caster && caster->state.ai.type == ai::AI_TYPE_NONE) ? caster->sessionid : -1;
            // Server stability step 2 (Nov 28): refresh the generations
            // alongside the sessions (unconditional for the target, which
            // is never NULL here; the caster generation only when the
            // caster is known — a NULL caster keeps the old snapshot,
            // like casterncn, instead of inventing generation 0).
            rpg_dots[i].targetgeneration = target->botgeneration;
            if(caster) rpg_dots[i].castergeneration = caster->botgeneration;
            return;
        }
        rpg_dot d;
        d.targetcn = target->clientnum;
        d.casterncn = caster ? caster->clientnum : -1;
        // MMO hardening (Nov 27): snapshot the sessions so a clientnum
        // reused after a reconnect never inherits this DoT. Humans carry
        // a random per-connect sessionid; AI carries none.
        d.targetsession = target->state.ai.type == ai::AI_TYPE_NONE ? target->sessionid : -1;
        d.castersession = (caster && caster->state.ai.type == ai::AI_TYPE_NONE) ? caster->sessionid : -1;
        // Server stability step 2 (Nov 28): snapshot the bot generations
        // too (unconditional — humans sit at 0).
        d.targetgeneration = target->botgeneration;
        d.castergeneration = caster ? caster->botgeneration : 0;
        d.ability = ability;
        d.tickdmg = dd->tickdmg + (dd->attr >= 0 ? (caster ? rpg::effectiveattr(caster->name, level, dd->attr) : rpg::attrscore(level, dd->attr)) : 0);
        d.tickms = dd->tickms;
        d.ticksleft = ticks;
        d.nexttick = totalmillis + dd->tickms;
        // Vector cap (Nov 28, Claude plan item 6): the direct damage
        // already happened; only the over-time part is dropped, with a log.
        if(rpg_dots.length() >= RPG_MAX_DOTS)
        {
            conoutf("rpg: dot cap hit (%d), dropping %s on '%s'", RPG_MAX_DOTS, rpg::ability(ability).name, target->name);
            return;
        }
        rpg_dots.add(d);
        const rpg::abilitydef &ab = rpg::ability(ability);
        conoutf("rpg: %s applies to '%s' (%ds)", ab.name, target->name, dd->durationms/1000);
    }

    static void rpg_dottick()
    {
        if(rpg_dots.empty() || !rpg::connected()) return;
        // v0.1.47 notes fix 5: as in rpg_projectiletick above, a DoT on a
        // BG enemy player must keep ticking (monsteronly would drop it).
        bool bg_pvp = rpg::mapactive(smapname) && (m_ctf || m_koth || m_tff);
        loopvrev(rpg_dots)
        {
            // DoT crash hardening (Nov 8, .54 log): the .54 crash landed
            // inside a Venom Shot tick, after the PvP gear log line and
            // before the tick log line — i.e. inside dodamage or in the
            // lines right after it. The old code held a reference into
            // rpg_dots across dodamage, and dodamage can run death
            // handling that mutates the vector (reallocation would leave
            // the reference dangling). Snapshot the fields first, use the
            // index (not the reference) after dodamage, and re-validate
            // the dot still exists before touching it.
            int idx = i;
            int targetcn = rpg_dots[idx].targetcn;
            int casterncn = rpg_dots[idx].casterncn;
            int targetsession = rpg_dots[idx].targetsession;
            int castersession = rpg_dots[idx].castersession;
            int targetgeneration = rpg_dots[idx].targetgeneration;
            int castergeneration = rpg_dots[idx].castergeneration;
            int ability = rpg_dots[idx].ability;
            int tickdmg = rpg_dots[idx].tickdmg;
            int tickms = rpg_dots[idx].tickms;
            clientinfo *t = rpg_projfind(targetcn, !bg_pvp, targetsession, targetgeneration);
            bool gone = !t || t->state.state != CS_ALIVE || t->state.health <= 0;
            if(gone || rpg_dots[idx].ticksleft <= 0) { rpg_dots.remove(idx); continue; }
            if(totalmillis < rpg_dots[idx].nexttick) continue;
            rpg_dots[idx].nexttick += tickms;
            rpg_dots[idx].ticksleft--;
            clientinfo *caster = casterncn >= 0 ? rpg_projfind(casterncn, false, castersession, castergeneration) : NULL;
            vec nopush(0, 0, 0); // DoT: no knockback
            int hpbefore = t->state.health;
            int ticksleft = rpg_dots[idx].ticksleft;
            // DIAGNOSTIC (v0.1.64): log the target's state at tick time. The
            // .63 log showed a DoT ticking Janna AFTER her death was processed
            // (2 -> -4 hp), which the 'gone' check above should have prevented
            // by removing the dot. This line proves what the tick actually saw
            // (state/hp) before dodamage runs.
            conoutf("rpg: dot tick: due, target '%s', state %d, hp %d, ticksleft %d", t->name, t->state.state, t->state.health, ticksleft);
            fflush(stdout);
            dodamage(t, caster, tickdmg, WEAP_FIST, nopush, false);
            // Diagnostic (Nov 8): if the next crash log shows this line,
            // dodamage returned and the crash is after it; if it does not,
            // the crash is inside dodamage.
            conoutf("rpg: dot tick: dodamage returned for '%s'", t->name);
            fflush(stdout); // Diagnostic (v0.1.65): flush so the next log proves dodamage returned.
            // Re-validate: dodamage may have removed this dot or
            // reallocated the vector, so only touch it if it is still
            // the same dot at the same index.
            if(idx >= rpg_dots.length() || rpg_dots[idx].targetcn != targetcn || rpg_dots[idx].ability != ability ||
               rpg_dots[idx].targetgeneration != targetgeneration || rpg_dots[idx].castergeneration != castergeneration) continue;
            const rpg::abilitydef &ab = rpg::ability(ability);
            if(t->state.health == hpbefore)
                conoutf("rpg: %s tick evaded by '%s' (no damage, %d ticks left)", ab.name, t->name, ticksleft);
            else conoutf("rpg: %s ticks '%s' for %d (%d -> %d hp, %d ticks left)",
                    ab.name, t->name, tickdmg, hpbefore, t->state.health, ticksleft);
            fflush(stdout); // Diagnostic (v0.1.66): flush so the next log proves the tick result printed.
            if(ticksleft <= 0) rpg_dots.remove(idx);
            // Diagnostic (v0.1.66): prove the tick fully completed (re-validation, ability lookup, result print, removal check).
            conoutf("rpg: dot tick: done, target '%s', ticksleft %d", t->name, ticksleft);
            fflush(stdout);
        }
    }

    // --- RPG: Magi AoE Blizzard slow (Nov 29) ---
    // Timed movement debuff, applied by the Blizzard tick. Reuses the
    // networked weapon-effects path (WE_SLOWED, same as WE_SLIMED):
    // the effect rides the target's effects vector and updateEffects()
    // broadcasts N_EFFECT, so the client's fpsent::updateEffects
    // derives the slowed maxspeed for prediction; the server physics
    // maxspeed is derived in updateEffects() too, so monsters actually
    // slow down server-side. Refresh-on-tick: re-applying while slowed
    // resets the 5s clock (no stacking).
    // Ranger trio (Nov 29): pct selects the bit — 5% (Crippling Shot)
    // uses WE_SLOWED_STRONG, anything else the 3% WE_SLOWED (Blizzard).
    // The aoedef slowpct is the design intent; the enforced value is
    // the matching constant (RPG_SLOW_PCT / RPG_SLOW_STRONG_PCT).
    static void rpg_applyslow(clientinfo *target, int durationms, int pct = fpsent::RPG_SLOW_PCT)
    {
        if(!target || durationms <= 0) return;
        WeaponEffect slowbit = pct >= fpsent::RPG_SLOW_STRONG_PCT ? WE_SLOWED_STRONG : WE_SLOWED;
        loopv(target->effects) if(target->effects[i].type == slowbit)
        {
            target->effects[i].endTime = gamemillis + durationms;
            return;
        }
        AppliedWeaponEffect &e = target->effects.add();
        e.endTime = gamemillis + durationms;
        e.type = slowbit;
        // Diagnostic (Nov 29, Magi AoE): the slow is client-enforced via
        // N_EFFECT, so the server log is the only headless proof it was
        // applied. Refreshes (above) stay silent to avoid per-tick spam.
        conoutf("rpg: slow applied to '%s' for %dms (%d%%)", target->name, durationms, pct >= fpsent::RPG_SLOW_STRONG_PCT ? fpsent::RPG_SLOW_STRONG_PCT : fpsent::RPG_SLOW_PCT);
        fflush(stdout);
    }

    // --- RPG: Magi AoE spells (Nov 29) ---
    // Server-authoritative AoE: Arcane Nova (self burst), Flamestrike
    // (ground delayed burst + burn DoT), Blizzard (ground lingering zone
    // + slow). The server owns all state and damage; clients only place
    // the point (ground) and render visuals from N_RPG_AOE / AOELAND /
    // AOEEND. Damage, crits, XP, loot and quest credit flow through the
    // normal dodamage path, exactly like single-target casts.

    // Shared cast gate: the non-target checks every cast path runs.
    // Alive, character loaded, mana, cooldown, class gate — then spends
    // mana. Returns false (with a message to the caster) when the cast
    // cannot proceed. castready CONSUMES the cooldown on success, so
    // callers must only call this after all validation that should not
    // burn a cooldown (target find, LOS, point clamp). The class gate is
    // case-insensitive: the stored archetype may be lowercase while the
    // reqclass tokens are display names ("Magi"), and strcmp rejected
    // those characters on every cast (the known rpg_cast case bug, fixed
    // here as part of the extraction).
    static bool rpg_castgate(clientinfo *cq, int ability, int msgcn, int &level)
    {
        const rpg::abilitydef &ab = rpg::ability(ability);
        if(cq->state.state != CS_ALIVE)
        {
            sendf(msgcn, 1, "ris", N_SERVMSG, "\f2You must be alive to cast.");
            return false;
        }
        int xp = 0;
        if(!rpg::getstats(cq->name, level, xp))
        {
            sendf(msgcn, 1, "ris", N_SERVMSG, "\f2Character not loaded.");
            return false;
        }
        int mana = 0, maxmana = 0;
        rpg::getmana(cq->name, mana, maxmana);
        if(mana < ab.manacost)
        {
            defformatstring(msg)("\f2%s: \f7not enough mana (%d/%d).", ab.name, mana, ab.manacost);
            sendf(msgcn, 1, "ris", N_SERVMSG, msg);
            return false;
        }
        int waitms = 0;
        if(!rpg::castready(cq->name, ability, totalmillis, waitms))
        {
            defformatstring(msg)("\f2%s \f7on cooldown (%.1fs).", ab.name, waitms/1000.0f);
            sendf(msgcn, 1, "ris", N_SERVMSG, msg);
            return false;
        }
        if(ab.reqclass)
        {
            char arch[32]; arch[0] = '\0';
            rpg::chararchetype(cq->name, arch, sizeof(arch));
            bool allowed = false;
            const char *p = ab.reqclass;
            char token[32];
            while(*p)
            {
                while(*p == ' ') p++;
                if(!*p) break;
                int i = 0;
                while(*p && *p != ' ' && i < 31) token[i++] = *p++;
                token[i] = '\0';
                if(!strcasecmp(arch, token)) { allowed = true; break; }
            }
            if(!allowed)
            {
                defformatstring(gmsg)("\f2%s: \f7requires %s.", ab.name, ab.reqclass);
                sendf(msgcn, 1, "ris", N_SERVMSG, gmsg);
                return false;
            }
        }
        rpg::spendmana(cq->name, ab.manacost);
        return true;
    }

    // Live AoE state. One entry per active delayed burst or lingering
    // zone; one-shot self bursts resolve immediately and are never stored.
    struct rpg_aoe
    {
        int id;          // unique aoe id (N_RPG_AOE / AOELAND / AOEEND)
        int castercn;
        int casterlife;  // caster sessionid snapshot (humans; -1 for AI)
        int castergeneration; // bot generation snapshot (humans sit at 0)
        int ability;
        int damage;      // computed spell damage at cast (base + weapon + 2*Knowledge)
        int level;       // caster level snapshot
        vec pos;         // ground point, world units
        int landat;      // totalmillis when a delayed burst lands
        int endat;       // totalmillis when a lingering zone ends (0 = one-shot)
        int nexttick;    // totalmillis of the next zone tick
        bool landed;     // true once a delayed burst has resolved / a zone is live
    };
    static vector<rpg_aoe> rpg_aoes;
    static int rpg_aoenextid = 1;
    static const int RPG_MAX_AOES = 32; // global cap on live AoE entries

    // AoE damage formula: same branches as rpg_cast (base + weapon +
    // attribute). AoE spells (arcane/fire/ice) take the Knowledge branch.
    static int rpg_aoedamage(clientinfo *cq, const rpg::abilitydef &ab, int level)
    {
        if(!rpg::mapactive(smapname)) return ab.damage;
        if(!strcmp(ab.damagetype, "quick")) return ab.damage + rpg::weapondamage(cq->name);
        if(ab.melee) return ab.damage + rpg::weapondamage(cq->name) + rpg::effectiveattr(cq->name, level, rpg::ATTR_STRENGTH);
        if(!strcmp(ab.damagetype, "pierce") || !strcmp(ab.damagetype, "poison")) return ab.damage + rpg::weapondamage(cq->name) + 2*rpg::effectiveattr(cq->name, level, rpg::ATTR_DEXTERITY);
        return ab.damage + rpg::weapondamage(cq->name) + 2*rpg::effectiveattr(cq->name, level, rpg::ATTR_KNOWLEDGE);
    }

    // Apply one AoE hit to a single target: attack-table roll (per
    // target), dodamage, floating number, DoT. Mirrors the projectile
    // tick's yellow branch (one crit system). Returns true when damage
    // landed. The push is radial, away from the AoE centre.
    // Warrior trio (Nov 29): the roll takes ab.melee for isphysical /
    // ismelee, so a melee AoE (Sweeping Blow cone) can be parried and
    // blocked like any melee swing. All existing AoEs are spells
    // (melee=false), so their rolls are unchanged.
    static bool rpg_aoehit(clientinfo *caster, clientinfo *target, int ability, const vec &center, int damage, int level)
    {
        const rpg::abilitydef &ab = rpg::ability(ability);
        bool crit = false, blocked = false;
        int outcome = rpg::ATK_HIT;
        int outdmg = damage;
        if(rpg::mapactive(smapname))
        {
            float rollmiss = float(rand()%10000)/100.0f;
            float rolldodge = float(rand()%10000)/100.0f;
            float rollparry = float(rand()%10000)/100.0f;
            float rollcrit = float(rand()%10000)/100.0f;
            float rollblock = float(rand()%10000)/100.0f;
            bool dodged = false, parried = false;
            bool hit = rpg_atk_rollyellow(caster, target, level, ab.melee, ab.melee, rollmiss, rolldodge, rollparry, rollcrit, rollblock, damage, outdmg, crit, blocked, dodged, parried);
            outcome = hit ? (crit ? rpg::ATK_CRIT : rpg::ATK_HIT) : (dodged ? rpg::ATK_DODGE : parried ? rpg::ATK_PARRY : rpg::ATK_MISS);
            if(!hit) return false;
        }
        vec push(target->state.o); push.sub(center); push.z = 0;
        if(push.squaredlen() > 0.01f) push.normalize();
        int hpbefore = target->state.health;
        if(!dodamage(target, caster, outdmg, WEAP_FIST, push, false))
        {
            // Evading: no floating number, no DoT, not counted as a hit.
            conoutf("rpg: %s evaded by '%s' (no damage)", ab.name, target->name);
            fflush(stdout);
            return false;
        }
        if(caster && caster->state.ai.type == ai::AI_TYPE_NONE)
            sendf(caster->clientnum, 1, "ri5", N_RPG_FLOATDMG, outdmg, int(target->state.o.x*DMF), int(target->state.o.y*DMF), int((target->state.o.z+20)*DMF));
        rpg_applydot(caster, target, ability, level); // Flamestrike burn (no-op for non-DoT abilities)
        conoutf("rpg: %s hits '%s' for %d%s (%d -> %d hp)", ab.name, target->name, outdmg, crit ? " CRIT" : "", hpbefore, target->state.health);
        fflush(stdout);
        return true;
    }

    // Resolve one AoE burst or zone tick. Build the hit list FIRST (all
    // live valid targets in radius/zheight, nearest first, capped), then
    // apply damage per target, re-fetching each by clientnum + session +
    // generation right before the hit — kills mutate clients[], so a
    // pointer held across dodamage can dangle (same rule as the DoT and
    // projectile ticks). Returns the number of targets hit.
    static int rpg_aoeresolve(clientinfo *caster, int ability, const vec &pos, int damage, int level)
    {
        const rpg::abilitydef &ab = rpg::ability(ability);
        const rpg::aoedef *ae = rpg::abilityaoe(ability);
        if(!ae) return 0;
        bool bg_pvp = rpg::mapactive(smapname) && (m_ctf || m_koth || m_tff);
        struct rpg_aoehitcand { int cn; int session; int generation; float dist; };
        rpg_aoehitcand cands[64];
        int ncand = 0;
        loopv(clients)
        {
            clientinfo *t = clients[i];
            if(!t || t == caster) continue;
            if(t->state.ai.type == ai::AI_TYPE_MONSTER) { /* monster: always a candidate */ }
            else if(!(bg_pvp && caster && !isteam(t->team, caster->team))) continue; // monsters only, unless BG PvP vs an enemy player
            if(t->state.state != CS_ALIVE || t->state.health <= 0) continue;
            vec delta(t->state.o); delta.sub(pos);
            float dist2d = sqrtf(delta.x*delta.x + delta.y*delta.y);
            if(dist2d > ae->radius) continue;
            if(fabsf(t->state.o.z - pos.z) > ae->zheight) continue;
            if(ncand < 64)
            {
                cands[ncand].cn = t->clientnum;
                cands[ncand].session = t->state.ai.type == ai::AI_TYPE_NONE ? t->sessionid : -1;
                cands[ncand].generation = t->botgeneration;
                cands[ncand].dist = dist2d;
                ncand++;
            }
        }
        // Nearest first (selection sort; candidate count is small).
        loopi(ncand)
        {
            int best = i;
            loopj(ncand - i - 1) if(cands[i + 1 + j].dist < cands[best].dist) best = i + 1 + j;
            if(best != i) { rpg_aoehitcand tmp = cands[i]; cands[i] = cands[best]; cands[best] = tmp; }
        }
        int hits = 0;
        int n = min(ncand, ae->maxtargets);
        bool zone = ae->durationms > 0;
        loopi(n)
        {
            clientinfo *t = rpg_projfind(cands[i].cn, !bg_pvp, cands[i].session, cands[i].generation);
            if(!t || t->state.state != CS_ALIVE || t->state.health <= 0) continue;
            // Blizzard slow (Nov 29): a lingering zone slows every valid
            // target standing in it, each tick, whether or not the tick's
            // damage roll hits — the cold slows you, the damage is a
            // separate roll. Applied before the damage roll so a dodged
            // tick still slows. The zone's slowpct picks the bit (3%
            // Blizzard, 5% Crippling Shot — see rpg_applyslow).
            if(zone && ae->slowpct > 0) rpg_applyslow(t, fpsent::RPG_SLOW_DURATIONMS, ae->slowpct);
            if(rpg_aoehit(caster, t, ability, pos, damage, level)) hits++;
        }
        return hits;
    }

    // Self burst (Arcane Nova): no target needed — the burst is centred
    // on the caster. Runs the shared gate, resolves immediately,
    // broadcasts N_RPG_AOE + N_RPG_AOELAND + N_RPG_AOEEND (one-shot, not
    // kept in rpg_aoes), and syncs mana + cooldown to the caster.
    static void rpg_castself(clientinfo *cq, int ability, int msgcn)
    {
        const rpg::abilitydef &ab = rpg::ability(ability);
        int level = 1;
        if(!rpg_castgate(cq, ability, msgcn, level)) return;
        int damage = rpg_aoedamage(cq, ab, level);
        vec center(cq->state.o);
        int aoeid = rpg_aoenextid++;
        // Self burst (Dec 9, round 25): the effect position the client plays
        // at is the caster's FEET, not the eye. The eye origin put
        // torso-height nodes 32-40u above the ground and the low camera read
        // them as sky orbs (see sky-orb probe report). Damage still resolves
        // from `center` (the eye); only the broadcast position moves to the
        // feet. Ground-targeted AoEs are untouched (rpg_castground).
        // gamestate has no eyeheight field (see line ~4163), so the feet are
        // o.z minus the physent default eyeheight 14 (probe-measured:
        // player o.z 2076, feet 2062).
        vec fxpos(cq->state.o.x, cq->state.o.y, cq->state.o.z - 14.0f);
        sendfnear(center, RPG_FAR_RADIUS, 1, -1, "ri8", N_RPG_AOE, aoeid, cq->clientnum, ability, int(fxpos.x*DMF), int(fxpos.y*DMF), int(fxpos.z*DMF), 0);
        int hits = rpg_aoeresolve(cq, ability, center, damage, level);
        sendfnear(center, RPG_FAR_RADIUS, 1, -1, "ri2", N_RPG_AOELAND, aoeid);
        sendfnear(center, RPG_FAR_RADIUS, 1, -1, "ri2", N_RPG_AOEEND, aoeid);
        int mana = 0, maxmana = 0;
        rpg::getmana(cq->name, mana, maxmana);
        if(cq->state.ai.type == ai::AI_TYPE_NONE) sendf(msgcn, 1, "ri3", N_RPG_MANA, mana, maxmana);
        if(cq->state.ai.type == ai::AI_TYPE_NONE) sendf(msgcn, 1, "ri3", N_RPG_CD, ability, ab.cooldownms);
        conoutf("rpg: '%s' casts %s (self burst, %d targets hit)", cq->name, ab.name, hits);
        fflush(stdout);
    }

    // Sweeping Blow cone (Warrior trio, Nov 29): instant melee cone —
    // hits every valid target in a 120-degree frontal arc (60-degree
    // half-angle, the same front cone as the melee target pick in
    // rpg_findtarget) within the ability's range, nearest first,
    // capped at 6. No target needed: the cone is centred on the
    // caster and aimed by the yaw advisory from the cast message
    // (the client faces the selected target, or keeps its own facing).
    // Runs the shared gate (mana/CD/class) like rpg_castself, so a
    // cone with nothing in front still spends mana and cooldown
    // (WoW-correct: a missed special still costs resources). No
    // N_RPG_AOE broadcast: a melee swing has no ground disc — the
    // attack animation is the visual, same as Power Strike.
    static void rpg_castcone(clientinfo *cq, int ability, int yaw, int advisory, int msgcn)
    {
        const rpg::abilitydef &ab = rpg::ability(ability);
        int level = 1;
        vec center(cq->state.o);
        vec fwd(-sinf(yaw*RAD), cosf(yaw*RAD), 0); // engine yaw->facing convention, cf. rpg_findtarget
        bool bg_pvp = rpg::mapactive(smapname) && (m_ctf || m_koth || m_tff);
        struct rpg_conehitcand { int cn; int session; int generation; float dist; };
        rpg_conehitcand cands[64];
        int ncand = 0;
        loopv(clients)
        {
            clientinfo *t = clients[i];
            if(!t || t == cq) continue;
            if(t->state.ai.type == ai::AI_TYPE_MONSTER) { /* monster: always a candidate */ }
            else if(!(bg_pvp && cq && !isteam(t->team, cq->team))) continue; // monsters only, unless BG PvP vs an enemy player
            if(t->state.state != CS_ALIVE || t->state.health <= 0) continue;
            vec delta(t->state.o); delta.sub(center);
            float dist = delta.magnitude();
            if(dist > ab.range) continue;
            if(dist > 0.75f) // standing on the caster counts as "in front", cf. rpg_findtarget
            {
                vec dir(delta); dir.normalize();
                if(fwd.dot(dir) < 0.5f) continue; // outside the 60-degree half-angle
            }
            if(ncand < 64)
            {
                cands[ncand].cn = t->clientnum;
                cands[ncand].session = t->state.ai.type == ai::AI_TYPE_NONE ? t->sessionid : -1;
                cands[ncand].generation = t->botgeneration;
                cands[ncand].dist = dist;
                ncand++;
            }
        }
        // Out of Range toast (Dec 23, Ed, all classes): nothing in
        // the cone but the selected/aimed target is beyond the cone's
        // range -> toast and refuse BEFORE the gate, so no mana or
        // cooldown is spent. A cone with nothing anywhere near still
        // runs the gate and spends, as before. Alive/loaded are
        // checked here only to keep the toast off dead/unloaded
        // casters; the gate below re-checks and messages those.
        if(ncand == 0 && cq->state.ai.type == ai::AI_TYPE_NONE && cq->state.state == CS_ALIVE)
        {
            int lvl = 1, xp = 0;
            if(rpg::getstats(cq->name, lvl, xp) && rpg_targetoutofrange(cq, ab, yaw, advisory))
            {
                sendf(msgcn, 1, "ris", N_RPG_NOTICE, "Out of Range");
                sendf(msgcn, 1, "ris", N_SERVMSG, "\f2Out of Range.");
                return;
            }
        }
        if(!rpg_castgate(cq, ability, msgcn, level)) return;
        int damage = rpg_aoedamage(cq, ab, level);
        // Nearest first (selection sort; candidate count is small).
        loopi(ncand)
        {
            int best = i;
            loopj(ncand - i - 1) if(cands[i + 1 + j].dist < cands[best].dist) best = i + 1 + j;
            if(best != i) { rpg_conehitcand tmp = cands[i]; cands[i] = cands[best]; cands[best] = tmp; }
        }
        const int maxhits = 6; // cone cap: nearest 6, like the AoE maxtargets caps (6-8)
        int hits = 0;
        loopi(min(ncand, maxhits))
        {
            clientinfo *t = rpg_projfind(cands[i].cn, !bg_pvp, cands[i].session, cands[i].generation);
            if(!t || t->state.state != CS_ALIVE || t->state.health <= 0) continue;
            if(rpg_aoehit(cq, t, ability, center, damage, level)) hits++;
        }
        int mana = 0, maxmana = 0;
        rpg::getmana(cq->name, mana, maxmana);
        if(cq->state.ai.type == ai::AI_TYPE_NONE) sendf(msgcn, 1, "ri3", N_RPG_MANA, mana, maxmana);
        if(cq->state.ai.type == ai::AI_TYPE_NONE) sendf(msgcn, 1, "ri3", N_RPG_CD, ability, ab.cooldownms);
        conoutf("rpg: '%s' casts %s (cone, %d targets hit)", cq->name, ab.name, hits);
        fflush(stdout);
    }

    // Ground AoE cast (Flamestrike, Blizzard): validates the point, runs
    // the shared gate, and creates a live AoE entry. Order matters: the
    // point is clamped and line-of-sight checked BEFORE the gate, so a
    // blocked or out-of-range point never spends mana or starts a
    // cooldown (the design's step 5 requirement — the doc lists the gate
    // first, but spending before the LOS check would burn resources on
    // a rejected point).
    static void rpg_castground(clientinfo *cq, int ability, const vec &pos)
    {
        if(cq && cq->state.ai.type == ai::AI_TYPE_NONE)
            rpg_gather_stop(cq, cq->clientnum, "You stop mining.", true);
        const rpg::abilitydef &ab = rpg::ability(ability);
        const rpg::aoedef *ae = rpg::abilityaoe(ability);
        int msgcn = cq->state.ai.type != ai::AI_TYPE_NONE ? cq->ownernum : cq->clientnum;
        if(!ae || ab.delivery != rpg::DELIVERY_AOE_GROUND)
        {
            sendf(msgcn, 1, "ris", N_SERVMSG, "\f2That spell cannot be placed on the ground.");
            return;
        }
        // Validate the point: finite and within the world. The DMF ints
        // decode to floats, so a NaN or a huge coordinate from a buggy or
        // malicious client is possible; NaN != NaN catches it, and the
        // bound catches absurd coordinates before they corrupt AoE state.
        if(pos.x != pos.x || pos.y != pos.y || pos.z != pos.z ||
           fabsf(pos.x) > 1e6f || fabsf(pos.y) > 1e6f || fabsf(pos.z) > 1e6f)
        {
            sendf(msgcn, 1, "ris", N_SERVMSG, "\f2Invalid target point.");
            return;
        }
        // Range check (Dec 23, Ed): a point beyond the spell's cast
        // range refuses with the HUD toast "Out of Range" instead of
        // silently clamping to max range and casting there. 2u of
        // slack absorbs client/server position lag on a ring placed
        // exactly at max range; points inside the slack still clamp.
        // Refusal is before the cast gate, so no mana/cooldown spent.
        vec clamped(pos);
        vec delta(clamped); delta.sub(cq->state.o); delta.z = 0;
        float dist = delta.magnitude();
        if(dist > ab.range + 2.0f)
        {
            if(cq->state.ai.type == ai::AI_TYPE_NONE)
                sendf(msgcn, 1, "ris", N_RPG_NOTICE, "Out of Range");
            sendf(msgcn, 1, "ris", N_SERVMSG, "\f2Out of Range.");
            return;
        }
        // Clamp horizontally to the spell's range from the caster.
        if(dist > ab.range && dist > 0.01f)
        {
            delta.mul(ab.range / dist);
            clamped.x = cq->state.o.x + delta.x;
            clamped.y = cq->state.o.y + delta.y;
        }
        // Snap the point down to the terrain (Dec 8, Flamestrike sky fix):
        // the point may come from a target's feetpos() while the target
        // is airborne (falling, jumping, or on a bad anchor — the
        // east-field imp anchor was 65u high, so Flamestrike spawned 53u
        // in the sky). A downward raycubepos from just above the point
        // finds the ground the spell actually lands on; on a miss the
        // point is left alone. Snapping before the LOS check means the
        // check tests the real landing point. This covers every ground
        // AoE (Arcane Nova, Flamestrike, Blizzard, Volley) since they
        // all pass through here.
        {
            vec from(clamped.x, clamped.y, clamped.z + 12.0f);
            vec hit;
            float d = raycubepos(from, vec(0, 0, -1), hit, 0, RAY_CLIPMAT|RAY_SKIPFIRST);
            if(d >= 0) clamped.z = hit.z;
        }
        // Line-of-sight from the caster's eye to the point (raycubelos).
        // Test to the point raised +4: a ray to the ground itself clips
        // the ground (the point sits on it), so the lowest height
        // rpg_hasspelllos uses (+4) is the honest test — the ground is
        // visible without the ray ending inside it.
        vec from(cq->state.o); from.z += 12.0f;
        vec to(clamped); to.z += 4.0f;
        vec hitpos;
        if(!raycubelos(from, to, hitpos))
        {
            // Diagnostic (Nov 29, Magi AoE): log the ray so a blocked
            // placement shows what it hit (from/to/hitpos).
            conoutf("rpg: castground LOS blocked: from (%.0f,%.0f,%.0f) to (%.0f,%.0f,%.0f) hit (%.0f,%.0f,%.0f)", from.x, from.y, from.z, to.x, to.y, to.z, hitpos.x, hitpos.y, hitpos.z);
            fflush(stdout);
            sendf(msgcn, 1, "ris", N_SERVMSG, "\f2No line of sight to that point.");
            return;
        }
        // Global cap (32): reject cleanly before the gate, so a full
        // board never burns mana or a cooldown.
        if(rpg_aoes.length() >= RPG_MAX_AOES)
        {
            sendf(msgcn, 1, "ris", N_SERVMSG, "\f2Too many active areas — wait for one to end.");
            return;
        }
        int level = 1;
        if(!rpg_castgate(cq, ability, msgcn, level)) return;
        int damage = rpg_aoedamage(cq, ab, level);
        // Max one active lingering zone per caster: end the old zone
        // cleanly (broadcast AOEEND) before adding the new one.
        if(ae->durationms > 0)
        {
            loopvrev(rpg_aoes) if(rpg_aoes[i].castercn == cq->clientnum)
            {
                const rpg::aoedef *old = rpg::abilityaoe(rpg_aoes[i].ability);
                if(old && old->durationms > 0)
                {
                    sendfnear(rpg_aoes[i].pos, RPG_FAR_RADIUS, 1, -1, "ri2", N_RPG_AOEEND, rpg_aoes[i].id);
                    rpg_aoes.remove(i);
                }
            }
        }
        rpg_aoe e;
        e.id = rpg_aoenextid++;
        e.castercn = cq->clientnum;
        e.casterlife = cq->state.ai.type == ai::AI_TYPE_NONE ? cq->sessionid : -1;
        e.castergeneration = cq->botgeneration;
        e.ability = ability;
        e.damage = damage;
        e.level = level;
        e.pos = clamped;
        e.landat = totalmillis + ae->delayms;
        e.endat = ae->durationms > 0 ? totalmillis + ae->durationms : 0;
        e.nexttick = ae->durationms > 0 ? totalmillis + ae->tickms : 0;
        e.landed = ae->delayms == 0;
        rpg_aoes.add(e);
        sendfnear(clamped, RPG_FAR_RADIUS, 1, -1, "ri8", N_RPG_AOE, e.id, cq->clientnum, ability, int(clamped.x*DMF), int(clamped.y*DMF), int(clamped.z*DMF), ae->delayms);
        int mana = 0, maxmana = 0;
        rpg::getmana(cq->name, mana, maxmana);
        if(cq->state.ai.type == ai::AI_TYPE_NONE) sendf(msgcn, 1, "ri3", N_RPG_MANA, mana, maxmana);
        if(cq->state.ai.type == ai::AI_TYPE_NONE) sendf(msgcn, 1, "ri3", N_RPG_CD, ability, ab.cooldownms);
        conoutf("rpg: '%s' casts %s at (%.0f,%.0f,%.0f)", cq->name, ab.name, clamped.x, clamped.y, clamped.z);
        fflush(stdout);
    }

    // Tick live AoEs (called from serverupdate alongside the projectile
    // and DoT ticks; no-op when empty). Validates the caster each entry
    // (connected, alive, same session) — a dead or disconnected caster
    // ends the AoE. Delayed bursts resolve once at landat (AOELAND, then
    // AOEEND + remove for one-shots); zones tick until endat (AOEEND).
    static void rpg_aoetick()
    {
        if(rpg_aoes.empty() || !rpg::connected()) return;
        loopvrev(rpg_aoes)
        {
            int idx = i;
            int id = rpg_aoes[idx].id;
            int castercn = rpg_aoes[idx].castercn;
            int casterlife = rpg_aoes[idx].casterlife;
            int castergen = rpg_aoes[idx].castergeneration;
            int ability = rpg_aoes[idx].ability;
            int damage = rpg_aoes[idx].damage;
            int level = rpg_aoes[idx].level;
            vec pos = rpg_aoes[idx].pos;
            clientinfo *caster = rpg_projfind(castercn, false, casterlife, castergen);
            bool castergone = !caster || caster->connectionState != CONNECTION_STATE_CONNECTED || caster->state.state != CS_ALIVE || caster->state.health <= 0;
            if(castergone)
            {
                sendfnear(pos, RPG_FAR_RADIUS, 1, -1, "ri2", N_RPG_AOEEND, id);
                rpg_aoes.remove(idx);
                continue;
            }
            const rpg::aoedef *ae = rpg::abilityaoe(ability);
            if(!ae) { rpg_aoes.remove(idx); continue; }
            if(!rpg_aoes[idx].landed && totalmillis >= rpg_aoes[idx].landat)
            {
                int hits = rpg_aoeresolve(caster, ability, pos, damage, level);
                sendfnear(pos, RPG_FAR_RADIUS, 1, -1, "ri2", N_RPG_AOELAND, id);
                conoutf("rpg: AoE %d (%s) lands, %d targets hit", id, rpg::ability(ability).name, hits);
                fflush(stdout);
                if(ae->durationms == 0)
                {
                    sendfnear(pos, RPG_FAR_RADIUS, 1, -1, "ri2", N_RPG_AOEEND, id);
                    rpg_aoes.remove(idx);
                }
                else rpg_aoes[idx].landed = true;
                continue;
            }
            if(rpg_aoes[idx].landed && ae->durationms > 0)
            {
                if(totalmillis >= rpg_aoes[idx].endat)
                {
                    sendfnear(pos, RPG_FAR_RADIUS, 1, -1, "ri2", N_RPG_AOEEND, id);
                    rpg_aoes.remove(idx);
                    continue;
                }
                if(totalmillis >= rpg_aoes[idx].nexttick)
                {
                    rpg_aoes[idx].nexttick += ae->tickms;
                    int hits = rpg_aoeresolve(caster, ability, pos, damage, level);
                    conoutf("rpg: AoE %d (%s) ticks, %d targets hit", id, rpg::ability(ability).name, hits);
                    fflush(stdout);
                }
            }
        }
    }

    // End + clear every live AoE (changemap / intermission). Broadcasts
    // AOEEND per entry so clients drop the visuals.
    static void rpg_purgeaoes()
    {
        loopvrev(rpg_aoes)
        {
            sendfnear(rpg_aoes[i].pos, RPG_FAR_RADIUS, 1, -1, "ri2", N_RPG_AOEEND, rpg_aoes[i].id);
            rpg_aoes.remove(i);
        }
    }

    void rpg_cast(clientinfo *cq, int ability, int yaw, int advisory)
    {
        // Mining channel interrupt (Dec 29): casting breaks the channel.
        if(cq && cq->state.ai.type == ai::AI_TYPE_NONE)
            rpg_gather_stop(cq, cq->clientnum, "You stop mining.", true);
        if(!rpg::connected() || !rpg::validability(ability)) return;
        // Battlegrounds (v0.1.40): BG bots cast during a match (their
        // owner client sends N_RPG_CAST as the bot); outside matches
        // only real players cast. Bots have no connection of their own,
        // so every message addressed to the caster goes to the bot's
        // owner instead: sendf to a bot clientnum would index the
        // engine client list out of bounds. interm > 0 is the 30s
        // scoreboard: bots stop casting there (intermission stops
        // their movement but not their think/logic, so without this
        // they would keep killing players after the game ended).
        bool bg_botcast = cq->state.ai.type != ai::AI_TYPE_NONE && bg_match_active && !bg_start_active && interm <= 0;
        if(cq->state.ai.type != ai::AI_TYPE_NONE && !bg_botcast) return; // only real players cast, except BG bots in a match
        int msgcn = cq->state.ai.type != ai::AI_TYPE_NONE ? cq->ownernum : cq->clientnum;
        // .58 hit-crash bracket (Nov 9): .53/.57 both crashed right after a
        // bot Spark Bolt hit a human, with the floatdmg diagnostic never
        // firing, while .54/.55 bot casts completed fine. Log the routing
        // for bot casts so the next log shows whether sendf was given a
        // sane client. fflush after each cast diagnostic: stdout is fully
        // buffered, so without it a crash loses the tail and the log can
        // not tell whether the crash is before or after a diagnostic.
        if(cq->state.ai.type != ai::AI_TYPE_NONE)
            conoutf("rpg: cast: bot '%s' msgcn %d ownernum %d clientnum %d", cq->name, msgcn, cq->ownernum, cq->clientnum);
            fflush(stdout);
        const rpg::abilitydef &ab = rpg::ability(ability);
        // Magi AoE self burst (Nov 29): no target needed — the burst is
        // centred on the caster. Branch before the target find.
        if(ab.delivery == rpg::DELIVERY_AOE_SELF)
        {
            rpg_castself(cq, ability, msgcn);
            return;
        }
        // Warrior trio (Nov 29): sweeping cone — no target needed, the
        // cone is centred on the caster and aimed by facing yaw.
        // Branch before the target find, like the self burst.
        if(ab.delivery == rpg::DELIVERY_CONE)
        {
            rpg_castcone(cq, ability, yaw, advisory, msgcn);
            return;
        }
        // Ground AoE sent as a targeted cast (Dec 27): BG bots cast
        // their whole kit through N_RPG_CAST, so a Ranger bot's
        // Crippling Shot / Volley (and any Magi ground spell in the
        // rotation) used to fall through to the instant targeted path
        // and land as a single-target hit with no zone, ring or
        // telegraph. Route it to the real ground cast at the advisory
        // target's feet (the same shortcut a player gets when casting
        // a ground AoE with a target selected); rpg_castground
        // re-validates range, line of sight, mana, cooldown and class.
        if(ab.delivery == rpg::DELIVERY_AOE_GROUND)
        {
            vec pos(cq->state.o);
            if(advisory >= 0) loopv(clients) if(clients[i]->clientnum == advisory) { pos = clients[i]->state.o; break; }
            pos.z -= 14.0f; // feet; castground snaps down to terrain
            rpg_castground(cq, ability, pos);
            return;
        }
        if(cq->state.state != CS_ALIVE)
        {
            sendf(msgcn, 1, "ris", N_SERVMSG, "\f2You must be alive to cast.");
            return;
        }
        int level = 1, xp = 0;
        if(!rpg::getstats(cq->name, level, xp))
        {
            sendf(msgcn, 1, "ris", N_SERVMSG, "\f2Character not loaded.");
            return;
        }
        clientinfo *target = rpg_findtarget(cq, ab, yaw, advisory);
        if(!target)
        {
            // Dec 23 (Ed): selected target beyond cast range gets the
            // HUD toast, exact text "Out of Range" (red failure notice,
            // same N_RPG_NOTICE pop-up as purchases/social). Human
            // casters only: a BG bot's owner must not get bot toasts.
            // The System-tab line stays for the log.
            if(cq->state.ai.type == ai::AI_TYPE_NONE && rpg_targetoutofrange(cq, ab, yaw, advisory))
                sendf(msgcn, 1, "ris", N_RPG_NOTICE, "Out of Range");
            defformatstring(msg)("\f2%s: \f7no target in range.", ab.name);
            sendf(msgcn, 1, "ris", N_SERVMSG, msg);
            return;
        }
        // Shared cast gate (Nov 29, Magi AoE): mana, cooldown, class gate
        // (now case-insensitive), then spends mana. Alive + character
        // loaded + target found were already checked above (the target
        // find comes first, so the "no target" message still wins); the
        // gate re-checks alive/loaded harmlessly.
        int mana = 0, maxmana = 0;
        if(!rpg_castgate(cq, ability, msgcn, level)) return;
        vec push(target->state.o);
        push.sub(cq->state.o);
        push.z = 0;
        if(push.squaredlen() > 0.01f) push.normalize();
        int hpbefore = target->state.health;
        // --- RPG: Shattered Shield stats (milestone step 5, additive; see src/rpg/stats.h) ---
        // Ability damage derives from attributes (automatic growth from level).
        // Melee: ability base + weapon + Strength (Power Strike's base is 35,
        // the basic swing's is 0 - CLEANUP item 8). Spell: base + weapon +
        // 2*Knowledge. Arrow: base + weapon + 2*Dexterity.
        // Quick filler (v0.1.146, damagetype "quick"): base + weapon ONLY, no
        // attribute. The filler shares the weapon term with the main attacks
        // but not the attribute term, so it stays below them at every level
        // while still growing with better weapons. Checked FIRST: a quick
        // melee attack must not take the Strength branch below.
        // RPG maps only.
        // Melee abilities can crit: the SERVER rolls (never the client) and the
        // crit is announced in the cast message so it is harness-observable.
        int castdmg = ab.damage;
        bool crit = false;
        bool atkblocked = false; // yellow: blocked (white reports it as its own outcome)
        int atkoutcome = rpg::ATK_HIT; // attack-table outcome (v0.1.146)
        bool atkforcecrit = false; // TEST-ONLY hook, snapshotted below
        if(rpg::mapactive(smapname))
        {
            if(!strcmp(ab.damagetype, "quick")) castdmg = ab.damage + rpg::weapondamage(cq->name); // v0.1.146 filler: base + weapon only, no attribute
            else if(ab.melee) castdmg = ab.damage + rpg::weapondamage(cq->name) + rpg::effectiveattr(cq->name, level, rpg::ATTR_STRENGTH); // Phase 2: Strength buff
            // Spell damage: ability base + weapon + 2xKnowledge. (stat_sparkbolt() is
            // exactly this with base 50; the table now carries each spell's
            // own base so the formula stays uniform.)
            // Arrow Shot (physical pierce): base + weapon + 2xDexterity instead.
            // Venom Shot (poison arrow, v0.1.8): same Dex scaling -- it's
            // an arrow, not a spell.
            else if(!strcmp(ab.damagetype, "pierce") || !strcmp(ab.damagetype, "poison")) castdmg = ab.damage + rpg::weapondamage(cq->name) + 2*rpg::effectiveattr(cq->name, level, rpg::ATTR_DEXTERITY);
            else castdmg = ab.damage + rpg::weapondamage(cq->name) + 2*rpg::effectiveattr(cq->name, level, rpg::ATTR_KNOWLEDGE);
            // Melee-only crit REMOVED (v0.1.146): crit now comes from the
            // attack table in the instant path below, so ranged attacks can
            // crit too and there is one crit system, not two. Projectiles
            // roll at arrival in rpg_projectiletick.
            // TEST-ONLY hook (rpgforcecrit): snapshotted and cleared here,
            // exactly as before — any cast on an RPG map consumes it — and
            // applied by the instant roll below (melee only, as before).
            atkforcecrit = rpg_forcecrit;
            rpg_forcecrit = false; // one-shot: the hook never leaks into real casts
        }
        // Projectile delivery (Oct 21): range + LoS were already validated at
        // release above (shared with instant spells). Spawn the bolt; the
        // server tick moves it and applies damage on arrival.
        if(ab.delivery == rpg::DELIVERY_PROJECTILE)
        {
            rpg_projectile pr;
            pr.id = rpg_projnextid++;
            pr.castercn = cq->clientnum;
            pr.targetcn = target->clientnum;
            // MMO hardening (Nov 27): snapshot the sessions so a clientnum
            // reused after a reconnect never inherits this projectile.
            // Humans carry a random per-connect sessionid; AI carries none.
            pr.castersession = cq->state.ai.type == ai::AI_TYPE_NONE ? cq->sessionid : -1;
            pr.targetsession = target->state.ai.type == ai::AI_TYPE_NONE ? target->sessionid : -1;
            // Server stability step 2 (Nov 28): snapshot the bot
            // generations too (unconditional — humans sit at 0).
            pr.castergeneration = cq->botgeneration;
            pr.targetgeneration = target->botgeneration;
            pr.ability = ability;
            pr.damage = castdmg;
            pr.level = level;
            // v0.1.11 fix 12: spawn the bolt at the staff tip, not the chest,
            // so it looks like the Magi casts from the staff. Staff is held
            // forward/up when casting: push out along the facing direction.
            pr.pos = cq->state.o; pr.pos.z += 18; // ~staff/hand height
            vec staffdir(push); staffdir.mul(10); pr.pos.add(staffdir);
            pr.born = totalmillis;
            // Vector cap (Nov 28, Claude plan item 6): a dropped bolt
            // still spends the cast's mana and cooldown (already deducted
            // above), but no phantom N_RPG_PROJ goes out and no "casts"
            // line claims a bolt that does not exist.
            bool projadded = rpg_projectiles.length() < RPG_MAX_PROJECTILES;
            if(projadded) rpg_projectiles.add(pr);
            else { conoutf("rpg: projectile cap hit (%d), dropping bolt from '%s'", RPG_MAX_PROJECTILES, cq->name); fflush(stdout); }
            if(projadded)
            {
                conoutf("rpg: cast: proj pre-proj, msgcn %d", msgcn);
                fflush(stdout);
                sendfnear(pr.pos, RPG_NEAR_RADIUS, 1, -1, "ri8", N_RPG_PROJ, pr.id, pr.castercn, pr.targetcn, ability,
                          int(pr.pos.x*DMF), int(pr.pos.y*DMF), int(pr.pos.z*DMF));
                conoutf("rpg: '%s' casts %s at '%s' (projectile %d, %d dmg)",
                        cq->name, ab.name, target->name, pr.id, castdmg);
                fflush(stdout);
                defformatstring(cmsg)("\f2%s \f7flies toward %s.", ab.name, target->name);
                conoutf("rpg: cast: proj pre-servmsg, msgcn %d", msgcn);
                fflush(stdout);
                sendf(msgcn, 1, "ris", N_SERVMSG, cmsg);
            }
            // push fresh mana + cooldown to the caster for the RPG HUD
            conoutf("rpg: cast: proj pre-mana, msgcn %d", msgcn);
            fflush(stdout);
            rpg::getmana(cq->name, mana, maxmana);
            if(cq->state.ai.type == ai::AI_TYPE_NONE) sendf(msgcn, 1, "ri3", N_RPG_MANA, mana, maxmana);
            conoutf("rpg: cast: proj pre-cd, msgcn %d", msgcn);
            fflush(stdout);
            if(cq->state.ai.type == ai::AI_TYPE_NONE) sendf(msgcn, 1, "ri3", N_RPG_CD, ability, ab.cooldownms);
            conoutf("rpg: cast: proj done, msgcn %d", msgcn);
            fflush(stdout);
            return;
        }
        // --- RPG: WoW-style attack table (v0.1.146) ---
        // Instant hits roll here; projectiles roll at arrival in
        // rpg_projectiletick (their damage is stored un-rolled in
        // pr.damage). White (Basic Attack + "quick" fillers): one roll,
        // precedence miss > dodge > parry > glancing > block > crit >
        // crushing > hit. Yellow (specials): miss roll, then dodge/parry
        // concurrent block roll for physical attacks and the crit roll.
        // A miss/dodge/parry lands
        // nothing and applies no DoT; mana and cooldown are still spent
        // (WoW-correct: a missed special still costs mana and the GCD).
        bool atkavoided = false;
        if(rpg::mapactive(smapname))
        {
            bool iswhite = !strcmp(ab.key, "basicattack") || !strcmp(ab.damagetype, "quick");
            if(atkforcecrit && ab.melee)
            {
                // TEST-ONLY: force the next melee cast to crit (see
                // rpgforcecrit). Skips the table entirely, as before.
                rpg_atkfighter af;
                rpg_atk_attacker(cq, level, af);
                crit = true;
                atkoutcome = rpg::ATK_CRIT;
                castdmg = int(castdmg*af.critmult + 0.5f);
            }
            else if(iswhite)
            {
                int outdmg = castdmg;
                float roll = float(rand()%10000)/100.0f;
                atkoutcome = rpg_atk_rollwhite(cq, target, level, ab.melee, roll, castdmg, outdmg);
                castdmg = outdmg;
                crit = (atkoutcome == rpg::ATK_CRIT);
                if(atkoutcome == rpg::ATK_MISS || atkoutcome == rpg::ATK_DODGE || atkoutcome == rpg::ATK_PARRY) atkavoided = true;
            }
            else
            {
                float rollmiss = float(rand()%10000)/100.0f;
                float rolldodge = float(rand()%10000)/100.0f;
                float rollparry = float(rand()%10000)/100.0f;
                float rollcrit = float(rand()%10000)/100.0f;
                float rollblock = float(rand()%10000)/100.0f;
                bool isphysical = ab.melee || !strcmp(ab.damagetype, "pierce") || !strcmp(ab.damagetype, "poison") || !strcmp(ab.damagetype, "quick");
                int outdmg = castdmg;
                bool atkdodged = false, atkparried = false;
                bool hit = rpg_atk_rollyellow(cq, target, level, isphysical, ab.melee, rollmiss, rolldodge, rollparry, rollcrit, rollblock, castdmg, outdmg, crit, atkblocked, atkdodged, atkparried);
                castdmg = outdmg;
                atkoutcome = hit ? (crit ? rpg::ATK_CRIT : rpg::ATK_HIT) : (atkdodged ? rpg::ATK_DODGE : atkparried ? rpg::ATK_PARRY : rpg::ATK_MISS);
                if(!hit) atkavoided = true;
            }
        }
        if(atkavoided)
        {
            // Nothing landed: no dodamage, no DoT, no floating number.
            // Mana and cooldown are still spent (see above).
            conoutf("rpg: '%s' casts %s on '%s': %s", cq->name, ab.name, target->name, rpg::atkoutcomename(atkoutcome));
            fflush(stdout);
            if(atkoutcome == rpg::ATK_MISS) { defformatstring(msg)("\f2%s \f7misses %s.", ab.name, target->name); sendf(msgcn, 1, "ris", N_SERVMSG, msg); }
            else if(atkoutcome == rpg::ATK_DODGE) { defformatstring(msg)("\f2%s \f7is dodged by %s.", ab.name, target->name); sendf(msgcn, 1, "ris", N_SERVMSG, msg); }
            else { defformatstring(msg)("\f2%s \f7is parried by %s.", ab.name, target->name); sendf(msgcn, 1, "ris", N_SERVMSG, msg); }
            rpg::getmana(cq->name, mana, maxmana);
            if(cq->state.ai.type == ai::AI_TYPE_NONE) sendf(msgcn, 1, "ri3", N_RPG_MANA, mana, maxmana);
            if(cq->state.ai.type == ai::AI_TYPE_NONE) sendf(msgcn, 1, "ri3", N_RPG_CD, ability, ab.cooldownms);
            return;
        }
        if(!dodamage(target, cq, castdmg, WEAP_FIST, push, false)) // real plumbing: kills feed the XP hook
        {
            // Evading: dodamage already told the caster why. No DoT, no
            // slow, no hit claim, no floating number. Mana/cooldown stay
            // spent, same as a miss.
            conoutf("rpg: '%s' casts %s on '%s': evaded", cq->name, ab.name, target->name);
            fflush(stdout);
            rpg::getmana(cq->name, mana, maxmana);
            if(cq->state.ai.type == ai::AI_TYPE_NONE) sendf(msgcn, 1, "ri3", N_RPG_MANA, mana, maxmana);
            if(cq->state.ai.type == ai::AI_TYPE_NONE) sendf(msgcn, 1, "ri3", N_RPG_CD, ability, ab.cooldownms);
            return;
        }
        rpg_applydot(cq, target, ability, level); // Rend bleed (no-op for non-DoT abilities)
        // Warrior trio (Nov 29): slow on hit — Concussive Blow leaves
        // the target dizzy and walking slow. Only on a landed hit
        // (this line is past the avoid early-return, so a dodged /
        // parried / missed hit slows nothing). No-op for other
        // abilities; the slowpct picks the bit in rpg_applyslow.
        const rpg::slowdef *sd = rpg::abilityslow(ability);
        if(sd) rpg_applyslow(target, sd->durationms, sd->slowpct);
        conoutf("rpg: '%s' casts %s on '%s' for %d%s%s (%d -> %d hp)", cq->name, ab.name, target->name, castdmg, crit ? " CRIT" : "", atkoutcome == rpg::ATK_GLANCING ? " GLANCING" : (atkoutcome == rpg::ATK_BLOCK || atkblocked ? " BLOCKED" : ""), hpbefore, target->state.health);
        fflush(stdout);
        conoutf("rpg: cast: pre-servmsg, msgcn %d", msgcn);
        fflush(stdout);
        if(atkoutcome == rpg::ATK_GLANCING) { defformatstring(msg)("\f2%s \f7glances %s for %d damage.", ab.name, target->name, castdmg); sendf(msgcn, 1, "ris", N_SERVMSG, msg); }
        else if(atkoutcome == rpg::ATK_BLOCK) { defformatstring(msg)("\f2%s \f7is blocked by %s for %d damage.", ab.name, target->name, castdmg); sendf(msgcn, 1, "ris", N_SERVMSG, msg); }
        else if(atkblocked && crit) { defformatstring(msg)("\f2%s \f3CRIT \f7hits %s for %d damage (blocked).", ab.name, target->name, castdmg); sendf(msgcn, 1, "ris", N_SERVMSG, msg); }
        else if(atkblocked) { defformatstring(msg)("\f2%s \f7hits %s for %d damage (blocked).", ab.name, target->name, castdmg); sendf(msgcn, 1, "ris", N_SERVMSG, msg); }
        else { defformatstring(msg)("\f2%s %s\f7hits %s for %d damage.", ab.name, crit ? "\f3CRIT " : "", target->name, castdmg); sendf(msgcn, 1, "ris", N_SERVMSG, msg); }
        // Battlegrounds (v0.1.40): floating damage number, attacker
        // only (Ed: competitive, see damage dealt). Gold, above the
        // target's head; the client renders it via particle_text.
        conoutf("rpg: cast: pre-floatdmg, msgcn %d", msgcn);
        fflush(stdout);
        sendf(msgcn, 1, "ri5", N_RPG_FLOATDMG, castdmg, int(target->state.o.x*DMF), int(target->state.o.y*DMF), int((target->state.o.z+20)*DMF));
        // CTF crash diagnostic (Nov 8, .53 crash after a bot Spark Bolt hit
        // at 95 hp, no death): bracket the sends after the hits message so
        // the next log shows whether the crash is in floatdmg, mana/cd, or
        // after the cast returns (client-side processing).
        conoutf("rpg: cast: floatdmg sent, '%s' -> '%s'", cq->name, target->name);
        fflush(stdout);
        // push fresh mana + cooldown to the caster for the RPG HUD
        rpg::getmana(cq->name, mana, maxmana);
        if(cq->state.ai.type == ai::AI_TYPE_NONE) sendf(msgcn, 1, "ri3", N_RPG_MANA, mana, maxmana);
        if(cq->state.ai.type == ai::AI_TYPE_NONE) sendf(msgcn, 1, "ri3", N_RPG_CD, ability, ab.cooldownms);
        conoutf("rpg: cast: mana/cd sent, '%s' cast done", cq->name);
        fflush(stdout);
    }

    // --- RPG: Shattered Shield inventory (milestone step 4, additive; see src/rpg) ---
    // Server-authoritative inventory operations. The client only names an item
    // id / slot; every validation happens here. Equipment effects never leak
    // into FPS modes: the RPG map gate (rpg::mapactive) is checked on every op.

    // --- RPG: gathering / mining (Dec 29, Ed-approved; protocol 291) ---
    // Shared world nodes with a rotating active subset. The server owns
    // node state, the swing channel, yields, skill XP and quest credit;
    // content (placements/kinds) is data/rpg/gather_<map>.cfg via
    // rpg::loadgather, called from changemap beside loadnpcs/loadspawns.
    // Wire formats are documented in src/rpg/gathering.h. Every refusal
    // is a plain notice (rpg_qtoast) plus a loud log line, never silent.
    struct rpg_gathernodestate
    {
        bool active;
        int charges;
        int readyat; // totalmillis when a depleted node may rotate back in
    };
    static rpg_gathernodestate rpg_gathernodes[rpg::MAXGATHERNODES];
    struct rpg_gatherchan
    {
        int clientnum;
        int nodeid;
        int swingend;  // totalmillis the current swing lands
        vec startpos;  // drift past GATHER_MOVE_BREAK interrupts
    };
    static vector<rpg_gatherchan> rpg_gatherchans;
    // Full node sync is once per client per map (world entry); the map
    // name is the token, cleared on disconnect and map change.
    static std::map<int, std::string> rpg_gathersynced;

    static void rpg_gather_sendnode(clientinfo *cq, int nodeid)
    {
        if(nodeid < 0 || nodeid >= rpg::gathernodecount()) return;
        sendf(cq->clientnum, 1, "ri4", N_RPG_GATHERNODE, nodeid,
              rpg_gathernodes[nodeid].active ? 1 : 0, rpg_gathernodes[nodeid].charges);
    }
    static void rpg_gather_broadcastnode(int nodeid)
    {
        if(nodeid < 0 || nodeid >= rpg::gathernodecount()) return;
        sendf(-1, 1, "ri4", N_RPG_GATHERNODE, nodeid,
              rpg_gathernodes[nodeid].active ? 1 : 0, rpg_gathernodes[nodeid].charges);
    }
    static void rpg_gather_syncskill(clientinfo *cq)
    {
        loopi(rpg::SKILL_COUNT)
        {
            int xp = rpg::skillxp(cq->name, i);
            sendf(cq->clientnum, 1, "ri4", N_RPG_SKILL, i, xp, rpg::skilllevelforxp(xp));
        }
    }
    // World-entry sync: every node (inactive included, so the client
    // hides rotated-out models/markers) + skill rows. Called from
    // rpg_syncinv; the per-map token keeps repeat inv syncs cheap.
    static void rpg_gather_syncworld(clientinfo *cq)
    {
        if(!cq || cq->state.ai.type != ai::AI_TYPE_NONE) return;
        std::map<int, std::string>::iterator it = rpg_gathersynced.find(cq->clientnum);
        if(it != rpg_gathersynced.end() && it->second == smapname) return;
        rpg_gathersynced[cq->clientnum] = smapname;
        loopi(rpg::gathernodecount()) rpg_gather_sendnode(cq, i);
        rpg_gather_syncskill(cq);
        if(rpg::gathernodecount() > 0)
            conoutf("rpg: gathering: synced %d nodes + skills to '%s' on '%s'",
                    rpg::gathernodecount(), cq->name, smapname);
    }

    static rpg_gatherchan *rpg_gather_findchan(int clientnum)
    {
        loopv(rpg_gatherchans) if(rpg_gatherchans[i].clientnum == clientnum) return &rpg_gatherchans[i];
        return NULL;
    }
    // End a channel: tell nearby clients to stop the swing and restore
    // the equipped weapon model (the pickaxe was only ever a temporary
    // N_RPG_VWEP override; the pickaxe item is never equipped). Safe to
    // call when not channeling. cq may be NULL on disconnect teardown
    // paths where only the clientnum survives: then the stop still
    // broadcasts and the vwep restore is skipped (the client is gone,
    // and everyone else drops the model on N_CDIS).
    static void rpg_gather_stop(clientinfo *cq, int clientnum, const char *reason, bool notice)
    {
        loopvrev(rpg_gatherchans) if(rpg_gatherchans[i].clientnum == clientnum)
        {
            int nodeid = rpg_gatherchans[i].nodeid;
            rpg_gatherchans.remove(i);
            const rpg::gathernode *nd = rpg::gathernodeat(nodeid);
            vec at = nd ? vec(nd->x, nd->y, nd->z) : (cq ? cq->state.o : vec(0, 0, 0));
            sendfnear(at, RPG_NEAR_RADIUS, 1, -1, "ri6", N_RPG_GATHERACT, clientnum, nodeid, 0, 0, 0);
            if(cq) rpg_sendvwep(cq); // restore equipped weapon model
            conoutf("rpg: gathering: '%s' stops mining node %d (%s)",
                    cq ? cq->name : "?", nodeid, reason ? reason : "");
            if(notice && cq && reason && reason[0]) rpg_qtoast(cq, false, reason);
            return;
        }
    }
    static void rpg_gather_stopall(const char *reason)
    {
        while(rpg_gatherchans.length() > 0)
        {
            int cn = rpg_gatherchans[0].clientnum;
            rpg_gather_stop(getinfo(cn), cn, reason, false);
        }
    }

    // Map change: load this map's nodes, pick the starting active subset
    // per kind (random rotation), drop channels + sync tokens. Called
    // from changemap beside loadnpcs/loadspawns.
    static void rpg_gather_mapchange(const char *mapname)
    {
        rpg_gather_stopall("map change");
        rpg_gathersynced.clear();
        loopi(rpg::MAXGATHERNODES)
        {
            rpg_gathernodes[i].active = false;
            rpg_gathernodes[i].charges = 0;
            rpg_gathernodes[i].readyat = 0;
        }
        rpg::loadgather(mapname);
        // Starting subset: shuffle each kind's points, activate the first
        // `active` of them at full charges. The rest rotate in as live
        // nodes deplete (rpg_gathertick).
        loopi(rpg::gathernodecount())
        {
            const rpg::gathernode *nd = rpg::gathernodeat(i);
            if(nd) rpg_gathernodes[i].charges = nd->charges;
        }
        for(int k = 0; k < rpg::MAXGATHERKINDS; k++)
        {
            const rpg::gatherkind *kind = rpg::gatherkindat(k);
            if(!kind) break;
            int ids[rpg::MAXGATHERNODES], n = 0;
            loopi(rpg::gathernodecount())
                if(rpg::gathernodeat(i)->kindidx == k) ids[n++] = i;
            loopi(n) { int j = rnd(n); int t = ids[i]; ids[i] = ids[j]; ids[j] = t; }
            loopi(min(kind->active, n)) rpg_gathernodes[ids[i]].active = true;
            conoutf("rpg: gathering: kind '%s': %d of %d nodes active on '%s'",
                    kind->kind, min(kind->active, n), n, mapname ? mapname : "");
        }
    }

    // Bag-space pre-check BEFORE any charge/ingredient is consumed (the
    // loot-drop order bug must never repeat here): the item fits when a
    // stack already exists or a bag slot is free.
    static bool rpg_bagfits(clientinfo *cq, const char *itemid)
    {
        if(rpg::itemcount(cq->name, itemid) > 0) return true;
        rpg::itemstack inv[rpg::BAG_SLOTS];
        int n = 0;
        if(!rpg::getinventory(cq->name, inv, rpg::BAG_SLOTS, n)) return false;
        loopi(n) if(inv[i].item < 0) return true;
        return false;
    }

    static float rpg_gather_hdist(clientinfo *cq, const rpg::gathernode *nd)
    {
        float dx = cq->state.o.x - nd->x, dy = cq->state.o.y - nd->y;
        return sqrtf(dx*dx + dy*dy);
    }
    // Swing duration with the soft skill gate: below the requirement
    // each missing level adds 15% (cap x2.5); above it each level shaves
    // 2% (cap -30%). Never a hard lock.
    static int rpg_gather_swingms(const rpg::gatherkind *kind, int skilllevel)
    {
        float mult = 1.0f;
        int diff = skilllevel - kind->skillreq;
        if(diff < 0) { mult = 1.0f + 0.15f * (-diff); if(mult > 2.5f) mult = 2.5f; }
        else { mult = 1.0f - 0.02f * diff; if(mult < 0.7f) mult = 0.7f; }
        return (int)(kind->swingms * mult);
    }
    static void rpg_gather_startswing(clientinfo *cq, rpg_gatherchan *ch)
    {
        const rpg::gathernode *nd = rpg::gathernodeat(ch->nodeid);
        const rpg::gatherkind *kind = rpg::gatherkindof(nd);
        int level = rpg::skilllevelforxp(rpg::skillxp(cq->name, kind->skill));
        int ms = rpg_gather_swingms(kind, level);
        ch->swingend = totalmillis + ms;
        sendfnear(vec(nd->x, nd->y, nd->z), RPG_NEAR_RADIUS, 1, -1, "ri6",
                  N_RPG_GATHERACT, cq->clientnum, ch->nodeid, 1, ms, 0);
    }

    // N_RPG_GATHER handler. Pressing F on a node starts the channel;
    // pressing it again (any node) stops. All refusals are plain.
    static void rpg_gather(clientinfo *cq, int nodeid)
    {
        if(!cq) return;
        if(rpg_gather_findchan(cq->clientnum))
        {
            rpg_gather_stop(cq, cq->clientnum, "You stop mining.", true);
            return;
        }
        if(!rpg::connected() || cq->state.ai.type != ai::AI_TYPE_NONE)
        { rpg_qtoast(cq, false, "Mining is not available right now."); return; }
        if(!rpg::mapactive(smapname))
        { rpg_qtoast(cq, false, "You cannot mine here."); return; }
        if(cq->state.state != CS_ALIVE)
        { rpg_qtoast(cq, false, "You must be alive to mine."); return; }
        int level = 1, xp = 0;
        if(!rpg::getstats(cq->name, level, xp))
        { rpg_qtoast(cq, false, "Mining is not available right now (character data is not ready)."); return; }
        const rpg::gathernode *nd = rpg::gathernodeat(nodeid);
        const rpg::gatherkind *kind = rpg::gatherkindof(nd);
        if(!nd || !kind)
        {
            rpg_qtoast(cq, false, "There is nothing to mine there.");
            conoutf("rpg: gathering: '%s' asked for unknown node %d on '%s'", cq->name, nodeid, smapname);
            return;
        }
        if(!rpg_gathernodes[nodeid].active || rpg_gathernodes[nodeid].charges <= 0)
        {
            defformatstring(msg)("That %s vein is tapped out. Look for another.", kind->kind);
            rpg_qtoast(cq, false, msg);
            rpg_gather_sendnode(cq, nodeid); // resync the stale client view
            return;
        }
        if(rpg_gather_hdist(cq, nd) > rpg::GATHER_RANGE ||
           fabsf(cq->state.o.z - nd->z) > rpg::GATHER_RANGE_Z)
        {
            rpg_qtoast(cq, false, "Too far away to mine that. Move closer and press F.");
            return;
        }
        if(rpg::itemcount(cq->name, rpg::GATHER_TOOL_ITEM) < 1)
        {
            rpg_qtoast(cq, false, "You need a pickaxe in your pack to mine.");
            conoutf("rpg: gathering: '%s' refused at node %d: no pickaxe", cq->name, nodeid);
            return;
        }
        if(!rpg_bagfits(cq, kind->item))
        {
            rpg_qtoast(cq, false, "Your pack is full. Make room before mining.");
            return;
        }
        rpg_gatherchan &ch = rpg_gatherchans.add();
        ch.clientnum = cq->clientnum;
        ch.nodeid = nodeid;
        ch.startpos = cq->state.o;
        // Pickaxe in hand for everyone watching; restored on stop.
        sendf(-1, 1, "riis", N_RPG_VWEP, cq->clientnum, rpg::GATHER_TOOL_VWEP);
        int skilllevel = rpg::skilllevelforxp(rpg::skillxp(cq->name, kind->skill));
        if(skilllevel < kind->skillreq)
        {
            defformatstring(msg)("This %s vein is hard work at %s %d (recommended %d) - swings are slower and may fail.",
                                 kind->kind, rpg::skillname(kind->skill), skilllevel, kind->skillreq);
            rpg_qmsg(cq, msg);
        }
        conoutf("rpg: gathering: '%s' starts mining node %d (%s, %d charges, %s %d)",
                cq->name, nodeid, kind->kind, rpg_gathernodes[nodeid].charges,
                rpg::skillname(kind->skill), skilllevel);
        rpg_gather_startswing(cq, &ch);
    }

    // One landed swing. Charge consumption is atomic per swing and
    // happens only after every check that can refuse has passed, so
    // multiple channelers on one node can never double-spend a charge:
    // whoever's swing lands first takes it, the rest see the new count.
    static void rpg_gather_landswing(clientinfo *cq, rpg_gatherchan *ch)
    {
        int nodeid = ch->nodeid;
        const rpg::gathernode *nd = rpg::gathernodeat(nodeid);
        const rpg::gatherkind *kind = rpg::gatherkindof(nd);
        if(!nd || !kind) { rpg_gather_stop(cq, cq->clientnum, "There is nothing to mine there.", true); return; }
        // Re-validate the world at land time (node may have depleted
        // under another miner, pickaxe may have left the pack).
        if(!rpg_gathernodes[nodeid].active || rpg_gathernodes[nodeid].charges <= 0)
        {
            defformatstring(msg)("That %s vein is tapped out. Look for another.", kind->kind);
            rpg_gather_stop(cq, cq->clientnum, msg, true);
            return;
        }
        if(rpg::itemcount(cq->name, rpg::GATHER_TOOL_ITEM) < 1)
        { rpg_gather_stop(cq, cq->clientnum, "You need a pickaxe in your pack to mine.", true); return; }
        if(!rpg_bagfits(cq, kind->item))
        { rpg_gather_stop(cq, cq->clientnum, "Your pack is full. Make room before mining.", true); return; }

        int skilllevel = rpg::skilllevelforxp(rpg::skillxp(cq->name, kind->skill));
        // Soft gate fail: no charge consumed, no XP, channel continues.
        if(skilllevel < kind->skillreq)
        {
            int failpct = 8 * (kind->skillreq - skilllevel);
            if(failpct > 60) failpct = 60;
            if(rnd(100) < failpct)
            {
                int ms = rpg_gather_swingms(kind, skilllevel);
                ch->swingend = totalmillis + ms;
                sendfnear(vec(nd->x, nd->y, nd->z), RPG_NEAR_RADIUS, 1, -1, "ri6",
                          N_RPG_GATHERACT, cq->clientnum, nodeid, 3, ms, 0);
                rpg_qmsg(cq, "The vein resists your pick. No ore this swing.");
                conoutf("rpg: gathering: '%s' swing failed on node %d (%s, %s %d < %d, %d%%)",
                        cq->name, nodeid, kind->kind, rpg::skillname(kind->skill),
                        skilllevel, kind->skillreq, failpct);
                return;
            }
        }

        // Rolls first, charge last: a rich swing grants 2 ore; stone and
        // gem are bonus rolls on top (never instead of the ore).
        int orecount = rnd(100) < 15 ? 2 : 1;
        int stonepct = !strcmp(kind->kind, "silver") ? 15 : 25;
        int gempct = !strcmp(kind->kind, "silver") ? 10 : (!strcmp(kind->kind, "iron") ? 4 : 2);
        bool bonusstone = rnd(100) < stonepct;
        bool bonusgem = rnd(100) < gempct;

        rpg_gathernodes[nodeid].charges--;
        bool depleted = rpg_gathernodes[nodeid].charges <= 0;
        if(depleted)
        {
            rpg_gathernodes[nodeid].active = false;
            rpg_gathernodes[nodeid].readyat = totalmillis + kind->respawnsec * 1000;
        }
        rpg_gather_broadcastnode(nodeid);

        if(!rpg::additem(cq->name, kind->item, orecount))
        {
            // Bag check above makes this unreachable in practice; if it
            // ever fires, refund the charge so the ore is not destroyed.
            rpg_gathernodes[nodeid].charges++;
            if(depleted) rpg_gathernodes[nodeid].active = true;
            rpg_gather_broadcastnode(nodeid);
            conoutf(CON_ERROR, "rpg: gathering: additem failed for '%s' %s x%d, charge refunded",
                    cq->name, kind->item, orecount);
            rpg_gather_stop(cq, cq->clientnum, "Your pack is full. Make room before mining.", true);
            return;
        }
        int counted[8];
        int ncounted = rpg::questongather(cq->name, kind->item, orecount, counted, 8);
        (void)ncounted;
        bool leveled = false;
        int newxp = rpg::addskillxp(cq->name, kind->skill, kind->xp, &leveled);
        if(newxp >= 0)
        {
            sendf(cq->clientnum, 1, "ri4", N_RPG_SKILL, kind->skill, newxp,
                  rpg::skilllevelforxp(newxp));
            if(leveled)
            {
                defformatstring(msg)("%s increased to %d!", rpg::skillname(kind->skill),
                                     rpg::skilllevelforxp(newxp));
                rpg_qtoast(cq, true, msg);
            }
        }
        int oreidx = rpg::finditem(kind->item);
        defformatstring(msg)("You mine %s%s.", rpg::itemname(oreidx), orecount > 1 ? " x2" : "");
        rpg_qmsg(cq, msg);
        conoutf("rpg: gathering: '%s' mines %s x%d from node %d (%d charges left%s, +%d %s xp)",
                cq->name, kind->item, orecount, nodeid, rpg_gathernodes[nodeid].charges,
                depleted ? ", depleted" : "", kind->xp, rpg::skillname(kind->skill));

        // Bonuses: granted only if they fit; a full pack loses the bonus,
        // never the ore, and the player is told.
        const char *bonuses[2] = { bonusstone ? "stone" : NULL, bonusgem ? "gem" : NULL };
        loopi(2) if(bonuses[i])
        {
            if(rpg_bagfits(cq, bonuses[i]) && rpg::additem(cq->name, bonuses[i], 1))
            {
                int bidx = rpg::finditem(bonuses[i]);
                rpg::questongather(cq->name, bonuses[i], 1, counted, 8);
                sendfnear(vec(nd->x, nd->y, nd->z), RPG_NEAR_RADIUS, 1, -1, "ri6",
                          N_RPG_GATHERACT, cq->clientnum, nodeid, 2, -1, bidx | (1 << 16));
                defformatstring(bmsg)("You also find %s.", rpg::itemname(bidx));
                rpg_qmsg(cq, bmsg);
                conoutf("rpg: gathering: '%s' bonus %s from node %d", cq->name, bonuses[i], nodeid);
            }
            else
            {
                defformatstring(bmsg)("No room in your pack for the %s you uncovered.", bonuses[i]);
                rpg_qmsg(cq, bmsg);
                conoutf("rpg: gathering: '%s' bonus %s lost, pack full (node %d)",
                        cq->name, bonuses[i], nodeid);
            }
        }

        rpg_syncinv(cq);
        if(ncounted > 0) rpg_syncquest(cq);

        if(depleted)
        {
            sendfnear(vec(nd->x, nd->y, nd->z), RPG_NEAR_RADIUS, 1, -1, "ri6",
                      N_RPG_GATHERACT, cq->clientnum, nodeid, 2, 0, oreidx | (orecount << 16));
            defformatstring(dmsg)("That %s vein is tapped out. Look for another.", kind->kind);
            rpg_gather_stop(cq, cq->clientnum, dmsg, true);
            return;
        }
        // Channel continues: report the yield with the next swing time,
        // then arm it (startswing re-sends state 1 for the anim loop).
        int level2 = rpg::skilllevelforxp(rpg::skillxp(cq->name, kind->skill));
        int ms = rpg_gather_swingms(kind, level2);
        sendfnear(vec(nd->x, nd->y, nd->z), RPG_NEAR_RADIUS, 1, -1, "ri6",
                  N_RPG_GATHERACT, cq->clientnum, nodeid, 2, ms, oreidx | (orecount << 16));
        rpg_gather_startswing(cq, ch);
    }

    // Channel + rotation tick, from serverupdate. Interrupts: movement
    // drift, death, leaving the RPG map, disconnect (client gone).
    // Cast/F interrupts hook their handlers directly.
    static void rpg_gathertick()
    {
        if(rpg::gathernodecount() <= 0 && rpg_gatherchans.length() <= 0) return;
        loopvrev(rpg_gatherchans)
        {
            rpg_gatherchan ch = rpg_gatherchans[i]; // copy: stop/land mutate the vector
            clientinfo *cq = getinfo(ch.clientnum);
            if(!cq || cq->connectionState != CONNECTION_STATE_CONNECTED ||
               cq->state.ai.type != ai::AI_TYPE_NONE)
            {
                rpg_gather_stop(NULL, ch.clientnum, "disconnect", false);
                continue;
            }
            if(cq->state.state != CS_ALIVE)
            {
                rpg_gather_stop(cq, ch.clientnum, "You stop mining.", false);
                continue;
            }
            float dx = cq->state.o.x - ch.startpos.x, dy = cq->state.o.y - ch.startpos.y;
            if(sqrtf(dx*dx + dy*dy) > rpg::GATHER_MOVE_BREAK)
            {
                rpg_gather_stop(cq, ch.clientnum, "You stop mining.", true);
                continue;
            }
            if(totalmillis >= ch.swingend)
            {
                rpg_gatherchan *live = rpg_gather_findchan(ch.clientnum);
                if(live) rpg_gather_landswing(cq, live);
            }
        }
        // Rotation: a kind below its active target pulls in a random
        // ready node (respawn delay elapsed) at full charges.
        for(int k = 0; k < rpg::MAXGATHERKINDS; k++)
        {
            const rpg::gatherkind *kind = rpg::gatherkindat(k);
            if(!kind) break;
            int active = 0;
            loopi(rpg::gathernodecount())
                if(rpg::gathernodeat(i)->kindidx == k && rpg_gathernodes[i].active) active++;
            while(active < kind->active)
            {
                int ready[rpg::MAXGATHERNODES], nready = 0;
                loopi(rpg::gathernodecount())
                {
                    if(rpg::gathernodeat(i)->kindidx != k) continue;
                    if(rpg_gathernodes[i].active) continue;
                    if(totalmillis < rpg_gathernodes[i].readyat) continue;
                    ready[nready++] = i;
                }
                if(nready <= 0) break;
                int id = ready[rnd(nready)];
                rpg_gathernodes[id].active = true;
                rpg_gathernodes[id].charges = rpg::gathernodeat(id)->charges;
                rpg_gather_broadcastnode(id);
                conoutf("rpg: gathering: node %d (%s) rotates in with %d charges",
                        id, kind->kind, rpg_gathernodes[id].charges);
                active++;
            }
        }
    }

    // Forge station anchor (smelting): the smithy forge mapmodel entity
    // (slot 100) at 2456,2300,2084 on rpg_01, measured from the .ogz.
    // Anchored to the forge itself, NOT the blacksmith NPC (~96u away),
    // so standing at the smith does not count as standing at the forge.
    static bool rpg_atforge(clientinfo *cq)
    {
        if(strcmp(smapname, "rpg_01")) return false;
        float dx = cq->state.o.x - 2456.0f, dy = cq->state.o.y - 2300.0f;
        return sqrtf(dx*dx + dy*dy) <= 40.0f && fabsf(cq->state.o.z - 2084.0f) <= 64.0f;
    }

    static bool rpg_checkinv(clientinfo *cq) // shared validation for inventory ops
    {
        if(!rpg::connected()) return false;
        if(!cq || cq->state.ai.type != ai::AI_TYPE_NONE) return false;
        int level = 1, xp = 0;
        if(!rpg::getstats(cq->name, level, xp)) return false; // character must be loaded
        if(!rpg::mapactive(smapname)) return false;           // RPG maps only
        return true;
    }

    static void rpg_syncinv(clientinfo *cq) // push inventory+equipment state to one client
    {
        if(!rpg::connected()) return;
        // Fixed 48-slot wire (Dec 1, protocol 276): getinventory emits
        // all 48 slots in slot order, so the serialisation is a fixed
        // 48-entry "id:count;..." string with ":0;" for an empty slot —
        // token POSITION is the slot, no slot prefixes needed. The
        // buffer must be bigger than a Cube `string` (260): 48 entries
        // run ~1 KB worst case (long item ids), and MAXTRANS is 5000,
        // so 2048 is safe on both ends. The client reads into the same
        // size — getstring() stops early on overflow WITHOUT consuming
        // the rest of the packet, so a 260-char read would desync the
        // following equipment string.
        rpg::itemstack inv[rpg::BAG_SLOTS];
        int n = 0, level = 1, xp = 0;
        if(!rpg::getinventory(cq->name, inv, rpg::BAG_SLOTS, n)) return;
        rpg::getstats(cq->name, level, xp);
        char invs[2048]; string eqs;
        invs[0] = eqs[0] = '\0';
        loopi(n)
        {
            if(inv[i].item < 0) concatstring(invs, ":0;", 2048); // empty slot
            else
            {
                defformatstring(e)("%s:%d;", rpg::item(inv[i].item).id, inv[i].count);
                concatstring(invs, e, 2048);
            }
        }
        loopi(rpg::SLOT_COUNT)
        {
            int id = rpg::equippeditem(cq->name, i);
            if(id >= 0)
            {
                defformatstring(e)("%d:%s;", i, rpg::item(id).id);
                concatstring(eqs, e);
            }
        }
        sendf(cq->clientnum, 1, "riiiss", N_RPG_INV, level, xp, invs, eqs);
        // v0.1.23 currency: copper sync alongside inventory (total copper int)
        // v0.1.25: "ri2" (type + payload int) - the old "ri" dropped the payload,
        // so the client always read 0 and inventory showed 0c (v0.1.24 item 2).
        sendf(cq->clientnum, 1, "ri2", N_RPG_GOLD, rpg::getcopper(cq->name));
        // PvP currency (Oct 31): Embers sync on the same pattern, as its
        // own message (never folded into copper). Blasque's shop reads it.
        sendf(cq->clientnum, 1, "ri2", N_RPG_EMBERS, rpg::getembers(cq->name));
        rpg_syncquest(cq); // quest chain v1: tracker + radar stay in sync
        rpg_syncclan(cq); // clan system v1: membership sync
        rpg_party_sync(cq); // Dec 29: roster + pending group/clan invite windows resync on login/map enter
        rpg_gather_syncworld(cq); // mining: full node + skill sync once per map (world entry)
        // .148: message of the day on login (System tab, like other clan notices).
        {
            int cid = rpg::clan_of(cq->name);
            if(cid > 0)
            {
                char motd[129];
                if(rpg::clan_getmotd(cid, motd, sizeof(motd)) && motd[0])
                {
                    defformatstring(mm)("Clan MOTD: %s", motd);
                    rpg_qmsg(cq, mm);
                }
            }
        }
    }

    static void rpg_sendvwep(clientinfo *cq) // broadcast this client's equipped weapon model
    {
        const char *path = rpg::equippedvwep(cq->name);
        sendf(-1, 1, "riis", N_RPG_VWEP, cq->clientnum, path ? path : "");
        conoutf("rpg: vwep for '%s' -> %s", cq->name, path && path[0] ? path : "(model default)");
    }

    // Armor attach (Nov 10, Ed's "true armor swapping"): broadcast this
    // client's equipped armor attach models, one N_RPG_ARMOR per slot.
    // Called on every equip/unequip so all clients render the new armor.
    static void rpg_sendarmor(clientinfo *cq)
    {
        static const int slots[7] = { rpg::SLOT_HEAD, rpg::SLOT_TORSO, rpg::SLOT_LEGS, rpg::SLOT_FEET, rpg::SLOT_CAPE, rpg::SLOT_OFFHAND, rpg::SLOT_SHOULDER };
        loopi(7)
        {
            const char *path = rpg::equippedattach(cq->name, slots[i]);
            sendf(-1, 1, "riiis", N_RPG_ARMOR, cq->clientnum, slots[i], path ? path : "");
        }
    }

    // Outfit appearance (Nov 10, Warrior equip test): resolve a model dir to
    // its playermodel index. The mapping lives in data/game_fps.cfg
    // (playermodeldir<N> = "<dir>") — the same file the client reads via
    // CubeScript aliases, so the indices match the client's by
    // construction. The server has no console alias system (see
    // command_server.h), so it parses the file directly instead of
    // getalias(). New archetypes only need a playermodeldir entry in
    // game_fps.cfg. Returns -1 when the dir is not registered.
    static int rpg_modelidx(const char *model)
    {
        if(!model || !model[0]) return -1;
        // Playermodel dirs, loaded once from data/game_fps.cfg and cached.
        // A missing or unreadable file leaves the table empty, so lookups
        // return -1 (the callers already handle that by keeping the
        // current playermodel).
        static char dirs[32][64];
        static bool loaded = false;
        if(!loaded)
        {
            loaded = true;
            loopi(32) dirs[i][0] = '\0';
            stream *f = openfile("data/game_fps.cfg", "r");
            if(f)
            {
                char line[512];
                while(f->getline(line, sizeof(line)))
                {
                    const char *p = line;
                    while(*p == ' ' || *p == '\t') p++;
                    if(strncmp(p, "playermodeldir", 14) || !isdigit(p[14])) continue;
                    const char *d = p + 14;
                    while(isdigit(*d)) d++;
                    if(*d != ' ' && *d != '\t' && *d != '=') continue;
                    int idx = atoi(p + 14);
                    if(idx < 0 || idx >= 32) continue;
                    const char *eq = strchr(p, '=');
                    if(!eq) continue;
                    const char *q1 = strchr(eq, '"');
                    if(!q1) continue;
                    const char *q2 = strchr(q1 + 1, '"');
                    if(!q2 || q2 == q1 + 1) continue;
                    size_t n = (size_t)(q2 - q1 - 1);
                    if(n >= sizeof(dirs[0])) n = sizeof(dirs[0]) - 1;
                    memcpy(dirs[idx], q1 + 1, n);
                    dirs[idx][n] = '\0';
                }
                delete f;
            }
            else conoutf("rpg: could not open data/game_fps.cfg, playermodel lookup disabled");
        }
        // Dec 27: legacy stored model dirs from before the race/class
        // combos (warrior_male) resolve to the Human combo instead of
        // logging "not registered" and keeping the default Ranger.
        if(!strcmp(model, "warrior_male")) { conoutf("rpg: legacy model warrior_male resolved to warrior_male_human"); model = "warrior_male_human"; }
        else if(!strcmp(model, "warrior_female")) { conoutf("rpg: legacy model warrior_female resolved to warrior_female_human"); model = "warrior_female_human"; }
        // Match the client's rpg_modelidx: stop at the first unregistered
        // index, so a gap in the file cannot resolve a later entry.
        loopi(32)
        {
            if(!dirs[i][0]) break;
            if(!strcmp(dirs[i], model)) return i;
        }
        return -1;
    }

    static void rpg_sendappear(clientinfo *cq, int pmidx) // broadcast this client's appearance change
    {
        sendf(-1, 1, "ri3", N_RPG_APPEAR, cq->clientnum, pmidx);
        conoutf("rpg: appear for '%s' -> playermodel %d", cq->name, pmidx);
    }

    // Apply an outfit appearance swap after a successful equip/unequip and
    // broadcast it live. suffix = outfit suffix to apply, or NULL to revert
    // to the base model. No-op (and returns false) when the swap fails.
    static bool rpg_applyoutfit(clientinfo *cq, const char *suffix)
    {
        char nm[64];
        if(!rpg::applyoutfit(cq->name, suffix, nm, sizeof(nm))) return false;
        int pm = rpg_modelidx(nm);
        if(pm < 0) { conoutf("rpg: appear: model '%s' not registered, no live swap", nm); return false; }
        cq->state.playermodel = pm;
        rpg_sendappear(cq, pm);
        return true;
    }

    // Fixed slots (Dec 1): move one inventory SLOT (from, to are slot
    // indices 0..47 — the server resolves them against its own cache
    // (rpg::moveinv) and never trusts an item id from the client.
    // Invalid moves are silently ignored (no error, no state change);
    // the client re-syncs and the bag visibly does not move. A valid
    // move persists via saveinv inside moveinv, then only this client
    // gets the authoritative slots back in N_RPG_INV. No rate limit:
    // a move only reorders items the player already owns.
    static void rpg_invmove(clientinfo *cq, int from, int to)
    {
        if(!rpg_checkinv(cq)) return;
        if(!rpg::moveinv(cq->name, from, to)) return;
        conoutf("rpg: '%s' moves inventory %d -> %d", cq->name, from, to);
        rpg_syncinv(cq);
    }

    void rpg_equip(clientinfo *cq, const char *itemid)
    {
        if(cq) rpg_gather_stop(cq, cq->clientnum, "You stop mining.", true);
        if(!rpg_checkinv(cq)) return;
        if(cq->state.state != CS_ALIVE) { sendf(cq->clientnum, 1, "ris", N_SERVMSG, "\f2You must be alive to equip."); return; }
        int id = rpg::finditem(itemid);
        if(rpg::equipitem(cq->name, itemid))
        {
            defformatstring(msg)("\f2%s \f7equipped.", rpg::itemname(id));
            sendf(cq->clientnum, 1, "ris", N_SERVMSG, msg);
            rpg_sendvwep(cq); // weapon model swap is visible to everyone
            rpg_sendarmor(cq); // armor attach swap is visible to everyone
            // Outfit equip: swap the character's appearance to the outfit
            // model and tell every client to render the new playermodel live.
            if(id >= 0 && rpg::item(id).outfit) rpg_applyoutfit(cq, rpg::item(id).outfit);
            rpg_syncinv(cq);
        }
        else
        {
            const char *deny = rpg::equipdeny();
            defformatstring(msg)("\f2%s", deny && deny[0] ? deny : "Cannot equip that.");
            sendf(cq->clientnum, 1, "ris", N_SERVMSG, msg);
        }
    }

    void rpg_unequip(clientinfo *cq, int slot)
    {
        if(cq) rpg_gather_stop(cq, cq->clientnum, "You stop mining.", true);
        if(!rpg_checkinv(cq)) return;
        // Outfit unequip: remember whether the slot held an outfit BEFORE the
        // unequip, so the appearance can revert to the base model after.
        int eid = rpg::equippeditem(cq->name, slot);
        bool wasoutfit = eid >= 0 && rpg::item(eid).outfit;
        if(rpg::unequipslot(cq->name, slot))
        {
            rpg_sendvwep(cq);
            rpg_sendarmor(cq);
            if(wasoutfit) rpg_applyoutfit(cq, NULL);
            rpg_syncinv(cq);
        }
        else sendf(cq->clientnum, 1, "ris", N_SERVMSG, "\f2Nothing equipped there.");
    }

    // Crafting Phase 2: buff duration in seconds on the server clock. Default 3600 = 1 hour
    // (approved). Tunable for headless expiry tests (set to a few seconds); the shipped
    // default never changes. rpg_use passes this to rpg::applybuff per use.
    // Declared here (before rpg_use) because VARs are only visible after their declaration point.
    VAR(rpg_buff_duration_sec, 1, 3600, 86400);

    void rpg_use(clientinfo *cq, const char *itemid)
    {
        if(!rpg_checkinv(cq)) return;
        if(cq->state.state != CS_ALIVE) { sendf(cq->clientnum, 1, "ris", N_SERVMSG, "\f2You must be alive to use that."); return; }
        int id = rpg::finditem(itemid);
        // Crafting Phase 2: buff consumables branch BEFORE the heal path (buff items have
        // heal 0, so usestack would reject them). Same-type re-use refreshes the timer via
        // applybuff; it never stacks. Vitality raises the HP cap only (no silent heal).
        if(id >= 0 && rpg::item(id).buffattr >= 0)
        {
            const rpg::itemdef &bd = rpg::item(id);
            if(!rpg::removeitem(cq->name, itemid, 1)) { sendf(cq->clientnum, 1, "ris", N_SERVMSG, "\f2You don't have that."); return; }
            int mag = rpg::buffmagnitude(bd.tier);
            if(!rpg::applybuff(cq->name, bd.buffattr, mag, rpg_buff_duration_sec))
            {
                rpg::additem(cq->name, itemid, 1); // refund: apply failed (character not cached)
                sendf(cq->clientnum, 1, "ris", N_SERVMSG, "\f2Cannot use that.");
                return;
            }
            char durbuf[32];
            if(rpg_buff_duration_sec >= 3600) snprintf(durbuf, sizeof(durbuf), "%d hour", rpg_buff_duration_sec/3600);
            else snprintf(durbuf, sizeof(durbuf), "%d seconds", rpg_buff_duration_sec);
            defformatstring(bmsg)("%s used: +%d %s for %s.", bd.name, mag, rpg::attrname(bd.buffattr), durbuf);
            rpg_qmsg(cq, bmsg);
            conoutf("rpg: '%s' gains +%d %s from %s (tier %s, %ds)", cq->name, mag, rpg::attrname(bd.buffattr), bd.name, rpg::crafttiername(bd.tier), rpg_buff_duration_sec);
            if(bd.buffattr == rpg::ATTR_VITALITY && rpg::mapactive(smapname))
            {
                int lvl = 1, xp = 0;
                if(rpg::getstats(cq->name, lvl, xp))
                {
                    int maxhp = rpg::stat_maxhp(lvl, rpg::buffbonus(cq->name, rpg::ATTR_VITALITY) + rpg::gearbonus(cq->name, rpg::ATTR_VITALITY)) + rpg::maxhpbonusvalue(cq->name);
                    cq->state.maxhealth = maxhp; // cap rises; current HP unchanged (no silent heal)
                    sendf(cq->clientnum, 1, "ri2", N_RPG_HPMAX, maxhp);
                }
            }
            rpg_syncinv(cq);
            rpg_syncbuffs(cq); // bundle: HUD buff row gains the new icon
            return;
        }
        int heal = rpg::usestack(cq->name, itemid);
        if(heal < 0) { sendf(cq->clientnum, 1, "ris", N_SERVMSG, "\f2Cannot use that."); return; }
        gamestate &gs = cq->state;
        gs.health = min(gs.maxhealth, gs.health + heal);
        defformatstring(msg)("\f2%s \f7used: +%d health.", rpg::itemname(id), heal);
        sendf(cq->clientnum, 1, "ris", N_SERVMSG, msg);
        conoutf("rpg: '%s' uses %s (+%d hp -> %d)", cq->name, rpg::itemname(id), heal, gs.health);
        rpg_syncinv(cq);
    }

    void rpg_dropitem(clientinfo *cq, const char *itemid)
    {
        if(!rpg_checkinv(cq)) return;
        if(cq->state.state != CS_ALIVE) return;
        int id = rpg::finditem(itemid);
        if(id < 0) { sendf(cq->clientnum, 1, "ris", N_SERVMSG, "\f2You don't have that."); return; }
        // strip it from the body first (it moves to the pack), then drop from the pack
        loopi(rpg::SLOT_COUNT) if(rpg::equippeditem(cq->name, i) == id) rpg::unequipslot(cq->name, i);
        if(!rpg::removeitem(cq->name, itemid, 1)) { sendf(cq->clientnum, 1, "ris", N_SERVMSG, "\f2You don't have that."); return; }
        int idx = rpg::spoilloot(id, cq->state.o.x, cq->state.o.y, cq->state.o.z, cq->name);
        rpg::setlootborn(idx, totalmillis);
        sendfnear(cq->state.o, RPG_NEAR_RADIUS, 1, -1, "ri6", N_RPG_LOOT, idx, id,
                  int(cq->state.o.x*DMF), int(cq->state.o.y*DMF), int(cq->state.o.z*DMF));
        defformatstring(msg)("\f2%s \f7dropped.", rpg::itemname(id));
        sendf(cq->clientnum, 1, "ris", N_SERVMSG, msg);
        conoutf("rpg: '%s' drops %s (drop #%d)", cq->name, rpg::itemname(id), idx);
        { defformatstring(ad)("item=%s count=1", itemid); rpg::gm_audit("item_dropped", cq->name, ad); }
        rpg_sendvwep(cq);
        rpg_syncinv(cq);
    }

    // v0.1.23 VENDOR: buy/sell (server-authoritative).
    // Buy: pay item value in copper, item goes to inventory. Vendor stock
    // is unlimited (no stock tracking in v1) — any known equippable item
    // can be bought. Sell: only equippable gear (weapons/armor, not
    // quest items, consumables, or materials) can be sold, for value/2.
    // Both sync inventory + copper to the client afterwards.
    void rpg_buy(clientinfo *cq, const char *itemid)
    {
        if(!rpg_checkinv(cq)) return;
        if(cq->state.state != CS_ALIVE) { sendf(cq->clientnum, 1, "ris", N_SERVMSG, "\f2You must be alive to trade."); return; }
        int id = rpg::finditem(itemid);
        if(id < 0) { sendf(cq->clientnum, 1, "ris", N_SERVMSG, "\f2Unknown item."); return; }
        const rpg::itemdef &d = rpg::item(id);
        if(d.slot == rpg::SLOT_NONE) { sendf(cq->clientnum, 1, "ris", N_SERVMSG, "\f2That cannot be bought."); return; }
        // PvP shop (Oct 31, Blasque): items with an emberprice are sold
        // for Embers ONLY, never copper — their copper value is 0 by
        // spec, so falling through to the copper path below would refuse
        // them as priceless. This branch runs BEFORE the copper path.
        // CLASS GATE (server-side, fail closed): the item's pvpclass
        // must match the buyer's class via rpg::classforname (archetype
        // first, model-dir fallback, same posture as the Oct 29 weapon
        // equip-gating in rpg::equipitem). UI hiding in Blasque's menu
        // is display only; a forged rpgbuy for another class's item
        // still dies here, with no item and no charge. Unknown class,
        // missing pvpclass, or a mismatch all refuse.
        if(d.emberprice > 0)
        {
            char cls[32];
            if(!d.pvpclass || !d.pvpclass[0] || !rpg::classforname(cq->name, cls, sizeof(cls)) || strcmp(cls, d.pvpclass))
            {
                rpg_qmsg(cq, "That is not for your class.");
                conoutf("rpg: pvp buy refused: '%s' (%s) tried %s (pvpclass %s)", cq->name, cls[0] ? cls : "unknown", rpg::itemname(id), d.pvpclass ? d.pvpclass : "(none)");
                return;
            }
            if(!rpg::spendembers(cq->name, d.emberprice))
            {
                defformatstring(msg)("\f2Not enough Embers (need %d).", d.emberprice);
                rpg_qmsg(cq, msg);
                sendf(cq->clientnum, 1, "ris", N_RPG_NOTICE, "Insufficient Funds");
                return;
            }
            if(!rpg::additem(cq->name, itemid, 1))
            {
                // Refund on failure (should not happen for known items).
                rpg::addembers(cq->name, d.emberprice);
                sendf(cq->clientnum, 1, "ris", N_SERVMSG, "\f2Purchase failed.");
                return;
            }
            defformatstring(msg)("\f2Bought %s for %d Embers.", rpg::itemname(id), d.emberprice);
            rpg_qmsg(cq, msg); // System chat line, item + cost
            sendf(cq->clientnum, 1, "ris", N_RPG_NOTICE, msg); // on-screen pop-up while the shop is open
            conoutf("rpg: '%s' buys %s for %d Embers", cq->name, rpg::itemname(id), d.emberprice);
            rpg_syncinv(cq);
            return;
        }
        // Vendor rule (Ed, Nov 13): Glimmer sells only items the buyer
        // can use. Classed weapons/armor require the buyer's class to
        // match (rpg::buyallowed mirrors the equip gate: weaponcat via
        // weaponcatallowed, armorclass via strcmp, class from
        // classforname — archetype first, model-dir fallback); unclassed
        // items (rings, necklaces, cape, puglin stick) are universal.
        // The shop display hides other classes' gear, but a forged
        // rpgbuy for another class's item still dies here, with no item
        // and no charge. Unknown class fails closed. PvP (ember-price)
        // items keep their own pvpclass gate above and never reach this.
        if(!rpg::buyallowed(cq->name, itemid))
        {
            rpg_qmsg(cq, "That is not for your class.");
            conoutf("rpg: buy refused: '%s' tried %s (wrong class)", cq->name, rpg::itemname(id));
            return;
        }
        int price = d.value;
        if(price <= 0) { sendf(cq->clientnum, 1, "ris", N_SERVMSG, "\f2That has no price."); return; }
        if(!rpg::spendcopper(cq->name, price))
        {
            defformatstring(msg)("\f2Not enough copper (need %d).", price);
            sendf(cq->clientnum, 1, "ris", N_SERVMSG, msg);
            sendf(cq->clientnum, 1, "ris", N_RPG_NOTICE, "Insufficient Funds");
            return;
        }
        if(!rpg::additem(cq->name, itemid, 1))
        {
            // Refund on failure (should not happen for known items).
            rpg::addcopper(cq->name, price);
            sendf(cq->clientnum, 1, "ris", N_SERVMSG, "\f2Purchase failed.");
            return;
        }
        defformatstring(msg)("\f2Bought %s for %d copper.", rpg::itemname(id), price);
        rpg_qmsg(cq, msg); // System chat line, item + cost
        sendf(cq->clientnum, 1, "ris", N_RPG_NOTICE, msg); // on-screen pop-up while the shop is open
        conoutf("rpg: '%s' buys %s for %dc", cq->name, rpg::itemname(id), price);
        rpg_syncinv(cq);
    }
    // Crafting Phase 1 (Oct 27, Ed's settled design): server-validated.
    // craft_fail_lose is the future toggle for failed-combo item loss:
    // 0 (default, settled) = a failed combo does NOTHING and items are
    // NOT lost; 1 = a failed combo consumes the ingredients. The toggle
    // exists now so flipping it later is a variable change, not a rewrite.
    VAR(craft_fail_lose, 0, 0, 1);

    // Push the player's discovered-recipe lines to one client. Lines are
    // pre-formatted server-side ("1 Grave Moss + 1 Old Bone = Herbal
    // Tonic"); the client displays them verbatim and never resolves
    // anything. Unknown keys (data changed since discovery) are skipped.
    static void rpg_sendrecipes(clientinfo *cq)
    {
        if(!rpg::connected() || !cq) return;
        char keys[64][256];
        int n = rpg::recipelist(cq->name, keys, 64);
        // Phase 3: the discovered list outgrew the 260-char `string`
        // buffer on both ends (6 Phase 1/2 lines just fit; 13+ do not —
        // R1 showed 5 lines, the 5th cut mid-word). Send in chunks: an
        // empty message clears the client's list first, then each chunk
        // (kept under 200 chars) appends. Single-threaded sends keep a
        // burst atomic; no protocol change beyond clear + append.
        sendf(cq->clientnum, 1, "ris", N_RPG_RECIPES, "");
        string out;
        out[0] = '\0';
        loopi(n)
        {
            const rpg::craftrecipe *r = rpg::craftrecipebykey(keys[i]);
            if(!r) continue;
            defformatstring(line)("%d %s + %d %s = %s",
                r->ingcount[0], rpg::itemname(rpg::finditem(r->ing[0])),
                r->ingcount[1], rpg::itemname(rpg::finditem(r->ing[1])),
                rpg::itemname(rpg::finditem(r->out)));
            if(out[0] && (int)strlen(out) + 1 + (int)strlen(line) > 200)
            {
                sendf(cq->clientnum, 1, "ris", N_RPG_RECIPES, out);
                out[0] = '\0';
            }
            if(out[0]) concatstring(out, "\n");
            concatstring(out, line);
        }
        if(out[0]) sendf(cq->clientnum, 1, "ris", N_RPG_RECIPES, out);
    }

    // v0.1.34: craft result notice — the server sends the outcome BOTH as
    // a dedicated result message (shown as a persistent line inside the
    // craft window, so it cannot be missed when the window stays open)
    // AND as the usual System-tab line. Relying on the System tab alone
    // is why the user never saw whether a craft worked.
    static void rpg_craftresult(clientinfo *cq, int ok, const char *line)
    {
        if(!cq || !line) return;
        sendf(cq->clientnum, 1, "riis", N_RPG_CRAFTRESULT, ok, line);
        rpg_qmsg(cq, line);
    }

    void rpg_craft(clientinfo *cq, const char *itema, const char *itemb)
    {
        if(!rpg_checkinv(cq)) return;
        if(cq->state.state != CS_ALIVE) { sendf(cq->clientnum, 1, "ris", N_SERVMSG, "\f2You must be alive to craft."); return; }
        if(!itema || !itema[0] || !itemb || !itemb[0]) { rpg_craftresult(cq, 0, "Choose two ingredients first."); return; }
        int ida = rpg::finditem(itema), idb = rpg::finditem(itemb);
        if(ida < 0 || idb < 0) { rpg_craftresult(cq, 0, "Unknown ingredient."); return; }
        char key[256];
        if(!rpg::craftkey(itema, itemb, key, sizeof(key))) { rpg_craftresult(cq, 0, "Unknown ingredient."); return; }
        const rpg::craftrecipe *r = rpg::craftrecipebykey(key);
        // Phase 3: an already-enhanced piece + material resolves back to
        // its base recipe (enhanced ids carry ss_item_enhbase). The
        // recorded recipe is the base pair, so one recipe covers a base
        // piece and all of its enhanced tiers.
        const char *enhgear = NULL;
        if(!r)
        {
            const char *cands[2] = { itema, itemb };
            for(int k = 0; k < 2 && !r; k++)
            {
                int cid = rpg::finditem(cands[k]);
                if(cid < 0) continue;
                const rpg::itemdef &cd = rpg::item(cid);
                if(cd.gearstat < 0 || !cd.enhbase) continue;
                const char *other = cands[1 - k];
                char bkey[256];
                if(!rpg::craftkey(cd.enhbase, other, bkey, sizeof(bkey))) continue;
                const rpg::craftrecipe *br = rpg::craftrecipebykey(bkey);
                if(br && br->enhance) { r = br; enhgear = cands[k]; }
            }
        }
        // Which slotted id is the gear, which the material (enhance only).
        const char *gearid = NULL, *matid = NULL;
        if(r && r->enhance)
        {
            if(enhgear) { gearid = enhgear; matid = !strcmp(enhgear, itema) ? itemb : itema; }
            else if(rpg::item(ida).type == rpg::ITEM_ARMOR) { gearid = itema; matid = itemb; }
            else { gearid = itemb; matid = itema; }
        }
        // Count check FIRST: never lose (or consume) what you don't have,
        // in either the success or the failure branch. Same-id slots need
        // the folded count (2 of one item); a recipe's own counts govern
        // when one matches.
        if(r && r->enhance)
        {
            if(rpg::itemcount(cq->name, gearid) < 1 || rpg::itemcount(cq->name, matid) < 1)
            { rpg_craftresult(cq, 0, "You don't have those ingredients."); return; }
        }
        else if(r)
        {
            if(!strcmp(r->ing[0], r->ing[1]))
            {
                if(rpg::itemcount(cq->name, r->ing[0]) < r->ingcount[0] + r->ingcount[1])
                { rpg_craftresult(cq, 0, "You don't have those ingredients."); return; }
            }
            else if(rpg::itemcount(cq->name, r->ing[0]) < r->ingcount[0] ||
                    rpg::itemcount(cq->name, r->ing[1]) < r->ingcount[1])
            { rpg_craftresult(cq, 0, "You don't have those ingredients."); return; }
        }
        else if(ida == idb)
        {
            if(rpg::itemcount(cq->name, itema) < 2) { rpg_craftresult(cq, 0, "You don't have those ingredients."); return; }
        }
        else if(rpg::itemcount(cq->name, itema) < 1 || rpg::itemcount(cq->name, itemb) < 1)
        { rpg_craftresult(cq, 0, "You don't have those ingredients."); return; }

        // Station recipes (Dec 29, smelting): forge-only. Refused plainly
        // with nothing consumed when the crafter is not at the smithy
        // forge (anchored to the forge entity, not the blacksmith NPC).
        if(r && r->station && !strcmp(r->station, "forge") && !rpg_atforge(cq))
        {
            rpg_craftresult(cq, 0, "You need to be at the forge in the smithy to smelt that.");
            conoutf("rpg: '%s' refused station craft %s + %s: not at the forge", cq->name, itema, itemb);
            return;
        }

        if(!r)
        {
            // Failed combo: settled behavior is NOTHING happens, items
            // stay. The toggle branch consumes them instead (future).
            if(craft_fail_lose)
            {
                rpg::removeitem(cq->name, itema, ida == idb ? 2 : 1);
                if(ida != idb) rpg::removeitem(cq->name, itemb, 1);
                rpg_syncinv(cq);
                rpg_craftresult(cq, 0, "That combination doesn't craft anything. Your materials were lost.");
            }
            else rpg_craftresult(cq, 0, "That combination doesn't craft anything.");
            conoutf("rpg: '%s' failed craft %s + %s (fail_lose %d)", cq->name, itema, itemb, craft_fail_lose);
            return;
        }

        if(r->enhance)
        {
            // Phase 3 enhancement: transform the piece in place, consume
            // the material. Nothing is removed until every gate passes,
            // so a refused enhance loses nothing.
            int gearidx = rpg::finditem(gearid), matidx = rpg::finditem(matid);
            if(gearidx < 0 || matidx < 0 || rpg::item(matidx).type != rpg::ITEM_MATERIAL)
            { rpg_craftresult(cq, 0, "That combination doesn't craft anything."); return; }
            // No equipped guard is needed here, deliberately: the count
            // check above already refuses when no inventory copy exists
            // (an equipped-only piece is not in inventory), and when a
            // pack copy exists the transform below consumes exactly that
            // copy — the equipped piece is never touched. An explicit
            // equipped check would wrongly refuse the spare-copy case.
            const rpg::itemdef &gd = rpg::item(gearidx);
            const rpg::itemdef &md = rpg::item(matidx);
            // Tier gate: unenhanced (no gear bonus) takes any material
            // tier; an enhanced piece takes ONLY a strictly higher-tier
            // material, so it can never be downgraded by accident.
            if(gd.gearstat >= 0 && md.tier <= gd.tier)
            {
                defformatstring(ref)("That piece is already enhanced to %s. Only a higher-tier material can improve it.", rpg::crafttiername(gd.tier));
                rpg_craftresult(cq, 0, ref);
                conoutf("rpg: '%s' refused enhance %s (tier %s) with %s (tier %s): not strictly higher",
                        cq->name, gearid, rpg::crafttiername(gd.tier), matid, rpg::crafttiername(md.tier));
                return;
            }
            // Output tier equals the material tier directly (NOT the
            // two-material midpoint rule); validation guarantees every
            // tier variant exists, so this is the exact tier variant.
            const char *outid = rpg::craftoutfortier(r, md.tier);
            rpg::removeitem(cq->name, gearid, 1);
            rpg::removeitem(cq->name, matid, 1);
            if(!rpg::additem(cq->name, outid, 1))
            {
                // Refund on failure (should not happen for known items).
                rpg::additem(cq->name, gearid, 1);
                rpg::additem(cq->name, matid, 1);
                rpg_craftresult(cq, 0, "Crafting failed.");
                rpg_syncinv(cq);
                return;
            }
            bool isnew = !rpg::recipediscovered(cq->name, r->key);
            if(isnew) rpg::discoverrecipe(cq->name, r->key);
            defformatstring(msg)("You enhance it into %s.", rpg::itemname(rpg::finditem(outid)));
            rpg_craftresult(cq, 1, msg);
            conoutf("rpg: '%s' enhances %s into %s (tier %s) with %s%s", cq->name,
                    gearid, outid, rpg::crafttiername(md.tier), matid,
                    isnew ? " [recipe discovered]" : "");
            if(rpg::queststate(cq->name, 7) == 2)
            {
                rpg::questsetstage(cq->name, 7, 3);
                bool leveled = false;
                int newlevel = rpg::awardxp(cq->name, 100, &leveled);
                if(newlevel > 0 && leveled) rpg_levelupfx(cq, newlevel);
                rpg_qmsg(cq, "Quest complete: Necessity Is the Mother of Invention (+100 XP)");
            }
            rpg_syncinv(cq);
            rpg_syncquest(cq);
            rpg_sendrecipes(cq);
            return;
        }

        // Bag-space check BEFORE consuming anything (Dec 29): the output
        // must fit once ingredients are gone. It fits when its stack
        // already exists, a slot is free, or consuming an ingredient
        // stack empties it and frees its slot. Refusing here keeps the
        // ingredients, instead of the old consume-then-refund path.
        {
            const char *outbase = r->out;
            bool fits = rpg::itemcount(cq->name, outbase) > 0 || rpg_bagfits(cq, outbase);
            if(!fits)
            {
                if(!strcmp(r->ing[0], r->ing[1]))
                    fits = rpg::itemcount(cq->name, r->ing[0]) <= r->ingcount[0] + r->ingcount[1];
                else
                    fits = rpg::itemcount(cq->name, r->ing[0]) <= r->ingcount[0] ||
                           rpg::itemcount(cq->name, r->ing[1]) <= r->ingcount[1];
            }
            if(!fits)
            {
                rpg_craftresult(cq, 0, "Your pack is full. Make room before crafting.");
                conoutf("rpg: '%s' refused craft %s + %s: pack full", cq->name, itema, itemb);
                return;
            }
        }
        // Success: tier from ingredient tiers (Phase 1 materials are all
        // common, so this is tier 0 today; the math is the real one, and
        // rarer variants will flow through it when they exist).
        int tiers[2] = { rpg::item(rpg::finditem(r->ing[0])).tier, rpg::item(rpg::finditem(r->ing[1])).tier };
        unsigned int seed = (unsigned int)(totalmillis ^ (gamemillis << 1) ^ (cq->clientnum * 2654435761u));
        int tier = rpg::craft_tier(tiers, 2, seed);
        const char *outid = rpg::craftoutfortier(r, tier);
        if(!strcmp(r->ing[0], r->ing[1])) rpg::removeitem(cq->name, r->ing[0], r->ingcount[0] + r->ingcount[1]);
        else
        {
            rpg::removeitem(cq->name, r->ing[0], r->ingcount[0]);
            rpg::removeitem(cq->name, r->ing[1], r->ingcount[1]);
        }
        if(!rpg::additem(cq->name, outid, r->outcount))
        {
            // Refund on failure (should not happen for known items).
            if(!strcmp(r->ing[0], r->ing[1])) rpg::additem(cq->name, r->ing[0], r->ingcount[0] + r->ingcount[1]);
            else { rpg::additem(cq->name, r->ing[0], r->ingcount[0]); rpg::additem(cq->name, r->ing[1], r->ingcount[1]); }
            rpg_craftresult(cq, 0, "Crafting failed.");
            rpg_syncinv(cq);
            return;
        }
        bool isnew = !rpg::recipediscovered(cq->name, key);
        if(isnew) rpg::discoverrecipe(cq->name, key);
        defformatstring(msg)("You craft %s.", rpg::itemname(rpg::finditem(outid)));
        rpg_craftresult(cq, 1, msg);
        conoutf("rpg: '%s' crafts %s (tier %s) from %s + %s%s", cq->name,
                rpg::itemname(rpg::finditem(outid)), rpg::crafttiername(tier),
                r->ing[0], r->ing[1], isnew ? " [recipe discovered]" : "");
        // Quest 7 (Necessity Is the Mother of Invention) completes on the
        // first craft AFTER Tomas's walkthrough (stage 2). Crafts before
        // the walkthrough still succeed and still record the recipe, but
        // do not complete the quest: the lesson is the point.
        if(rpg::queststate(cq->name, 7) == 2)
        {
            rpg::questsetstage(cq->name, 7, 3);
            bool leveled = false;
            int newlevel = rpg::awardxp(cq->name, 100, &leveled);
            if(newlevel > 0 && leveled) rpg_levelupfx(cq, newlevel);
            rpg_qmsg(cq, "Quest complete: Necessity Is the Mother of Invention (+100 XP)");
        }
        rpg_syncinv(cq);
        rpg_syncquest(cq);
        rpg_sendrecipes(cq);
    }

    void rpg_sell(clientinfo *cq, const char *itemid)
    {
        // Nov 18 (.139, Note 204): the old silent return here made a failed
        // sale look like nothing happened (no funds, no message), especially
        // for stacks. Report the failure so the player sees why.
        if(!rpg_checkinv(cq)) { rpg_qmsg(cq, "Sale did not go through. Your character is not loaded right now, try again."); return; }
        if(cq->state.state != CS_ALIVE) { sendf(cq->clientnum, 1, "ris", N_SERVMSG, "\f2You must be alive to trade."); return; }
        int id = rpg::finditem(itemid);
        if(id < 0) { sendf(cq->clientnum, 1, "ris", N_SERVMSG, "\f2Unknown item."); return; }
        const rpg::itemdef &d = rpg::item(id);
        // v0.1.31 (Ed, Oct 27): equipped items must NOT sell. The old
        // code silently unequipped then sold, so Ed sold worn gear
        // without meaning to. The equipped copy is never sold.
        // Nov 18 (.140, Notes 212/213/214): the v0.1.31 guard rejected
        // the WHOLE sale when the item type was equipped in any slot,
        // even though the player had extra copies in the bag. The bag
        // count (rpg::itemcount) already excludes equipped items
        // (equipitem moves one copy out of the inv map into the slot),
        // so selling the bag count never touches what is worn. The
        // equipped check now only fires when there is nothing in the
        // bag to sell (beforecount == 0), so the player is told to
        // unequip first instead of selling the equipped copy.
        // v0.1.31 (Ed, Oct 27): non-gear is sellable too, not just
        // equippable weapons/armor. Consumables and materials all
        // carry a value (potion 10, moss 3, bone 2, horn 6, hide 4),
        // so they sell at half value like gear. Quest items are the
        // only exception: they have value 0, so price 0 still blocks
        // them, protecting quest progress. Crafting does not exist
        // yet (items.cfg is only the content data layer), so selling
        // is the route Ed approved, not crafting use.
        if(d.type == rpg::ITEM_QUEST) { rpg_qmsg(cq, "That cannot be sold."); return; }
        int price = rpg::sellprice(id);
        if(price <= 0) { rpg_qmsg(cq, "That has no sell value."); return; }
        // v0.1.34 (Ed, Oct 28): sell-count bug — the user sold items and
        // the stack count never went down, and reopening inventory did
        // not fix it, so this was not a display refresh glitch. The old
        // failure messages went to N_SERVMSG (console only, invisible in
        // game), so a silent sale failure looked like nothing happened.
        // All sell messages now go through rpg_qmsg (System tab, visible),
        // and copper is granted ONLY when the server-side count is
        // verified to have dropped by exactly one — if removal does not
        // stick, no copper is granted and the player is told, instead of
        // money appearing while the item stays.
        // Nov 18 (.139, Note 204): sell the WHOLE stack in one atomic
        // transaction. The old code sold exactly one item per click, so a
        // stack needed a click per item (re-selecting each time, since the
        // UI clears the selection), and a stack sale often looked like
        // nothing happened. Selling the full stack at once is what the
        // player expects from a Sell button on a stack, and it is atomic:
        // the count must drop to zero and the full price (price x count)
        // is granted only then.
        int beforecount = rpg::itemcount(cq->name, itemid);
        if(beforecount <= 0)
        {
            // Nothing in the bag. If the only copy is the worn one,
            // say so (unequip first); otherwise the player has none.
            bool worn = false;
            loopi(rpg::SLOT_COUNT) if(rpg::equippeditem(cq->name, i) == id) { worn = true; break; }
            if(worn) rpg_qmsg(cq, "That is equipped. Unequip it first, then sell it.");
            else rpg_qmsg(cq, "You don't have that.");
            return;
        }
        if(!rpg::removeitem(cq->name, itemid, beforecount)) { rpg_qmsg(cq, "You don't have that."); return; }
        int aftercount = rpg::itemcount(cq->name, itemid);
        if(aftercount != 0)
        {
            rpg_qmsg(cq, "Sale did not go through. Your items are unchanged.");
            conoutf("rpg: sell verification failed for '%s' item %s (before %d, after %d)", cq->name, itemid, beforecount, aftercount);
            rpg_syncinv(cq);
            return;
        }
        int total = price * beforecount;
        rpg::addcopper(cq->name, total);
        string msg;
        if(beforecount > 1) { defformatstring(tmp)("%s x%d sold for %d copper.", rpg::itemname(id), beforecount, total); copystring(msg, tmp); }
        else { defformatstring(tmp)("%s sold for %d copper.", rpg::itemname(id), total); copystring(msg, tmp); }
        rpg_qmsg(cq, msg);
        conoutf("rpg: '%s' sells %s x%d for %dc", cq->name, rpg::itemname(id), beforecount, total);
        { defformatstring(ad)("item=%s count=%d copper=%d", itemid, beforecount, total); rpg::gm_audit("item_sold", cq->name, ad); }
        rpg_sendvwep(cq);
        rpg_syncinv(cq);
    }

    void suicide(clientinfo *ci, int type = 0)
    {
        gamestate &gs = ci->state;
        if(gs.state!=CS_ALIVE) return;
        ci->state.frags += smode ? smode->fragvalue(ci, ci) : -1;
        ci->state.deaths++;
        sendfnear(ci->state.o, RPG_FAR_RADIUS, 1, -1, "ri6", N_DIED, ci->clientnum, ci->clientnum, gs.frags, -2-type, 0);
        ci->position.setsize(0);
        bool didrespawn = false;
        if(smode) didrespawn = smode->died(ci, NULL);
        gs.lastdeath = gamemillis;
        if(!didrespawn)
        {
            gs.state = CS_DEAD;
            gs.deadflush = gs.lastdeath;
        }
    }

    void suicideevent::process(clientinfo *ci)
    {
        suicide(ci, this->type);
    }

    void explodeevent::process(clientinfo *ci)
    {
        gamestate &gs = ci->state;
        switch(WEAPONI(gun))
        {
            case WEAP_ROCKETL:
                if(!gs.rockets.remove(id)) return;
                break;

            case WEAP_GRENADIER:
                if(!gs.grenades.remove(id)) return;
                break;
        }
        sendfnear(ci->state.o, RPG_NEAR_RADIUS, 1, ci->ownernum, "ri4x", N_EXPLODEFX, ci->clientnum, gun, id, ci->ownernum);
        loopv(hits)
        {
            hitinfo &h = hits[i];
            clientinfo *target = getinfo(h.target);
            if(!target || target->state.state!=CS_ALIVE || (h.lifesequence!=target->state.lifesequence) || h.dist<0 || (WEAP_IS_EXPLOSIVE(gun) && h.dist>WEAP(gun,projradius))) continue;

            bool dup = false;
            loopj(i) if(hits[j].target==h.target) { dup = true; break; }
            if(dup) continue;
            int damage = game::getradialdamage(WEAP(gun,damage), gun, h.headshot, gs.quadmillis, h.dist/(WEAP_IS_EXPLOSIVE(gun)? WEAP(gun,projradius): WEAP(gun,range)));
            if (!WEAP_IS_EXPLOSIVE(gun)) direct = h.headshot;
            if(target==ci) damage /= GUN_EXP_SELFDAMDIV;
            dodamage(target, ci, damage, gun, h.dir, direct);
        }
    }

    void shotevent::process(clientinfo *ci)
    {
        gamestate &gs = ci->state;
        int wait = millis - gs.lastshot;
        if(!gs.isalive(gamemillis) || wait<gs.gunwait || (WEAP(gun,range) && from.dist(to) > WEAP(gun,range) + 1)) return;
        if (!CAN_SHOOT_WITH2(gs,gun))
        {
            DEBUG_ERROR("%s[%i], cannot shoot with %i", colorname(ci), gs.playerclass, gun);
            return;
        }
        gs.ammo[WEAPONI(gun)] = max(gs.ammo[WEAPONI(gun)]-WEAP(gun,numshots), 0);

        gs.lastshot = millis;
        gs.gunwait = WEAP(gun,attackdelay);
        if (numrays != WEAP(gun,numrays))
        {
            DEBUG_ERROR("%s, cannot shoot with %i numrays mismatch net: %i ours: %i", colorname(ci), gun, numrays, WEAP(gun,numrays));
            return;
        }
        sendfnear(from, RPG_NEAR_RADIUS, 1, ci->ownernum, "rii9ivx", N_SHOTFX, ci->clientnum, gun, id,
                int(from.x*DMF), int(from.y*DMF), int(from.z*DMF),
                int(to.x*DMF), int(to.y*DMF), int(to.z*DMF),
                numrays, numrays*sizeof(ivec)/sizeof(int), &rays,
                ci->ownernum);

        int damage;
        switch(WEAPONI(gun))
        {
            case WEAP_ROCKETL: gs.rockets.add(id); break;
            case WEAP_GRENADIER: gs.grenades.add(id); break;
            case WEAP_FLAMEJET: /*gs.flames.add(id);*/ break;
            default:
            {
                int totalrays = 0, maxrays = WEAP(gun,numrays);
                loopv(hits)
                {
                    hitinfo &h = hits[i];
                    clientinfo *target = getinfo(h.target);
                    if(!target || target->state.state!=CS_ALIVE || h.lifesequence!=target->state.lifesequence || h.rays<1 || h.dist > WEAP(gun,range) + 1) continue;

                    damage = h.rays*game::getdamageranged(WEAP(gun,damage), gun, headshot, gs.quadmillis, from, target->state.o);
                    gs.shotdamage += damage;

                    totalrays += h.rays;
                    if(totalrays>maxrays) continue;
                    dodamage(target, ci, damage, gun, h.dir, h.headshot);
                }
                break;
            }
        }
    }

    void pickupevent::process(clientinfo *ci)
    {
        gamestate &gs = ci->state;
        if(m_mp(gamemode) && !gs.isalive(gamemillis)) return;
        pickup(ent, ci->clientnum);
    }

    bool gameevent::flush(clientinfo *ci, int fmillis)
    {
        process(ci);
        return true;
    }

    bool timedevent::flush(clientinfo *ci, int fmillis)
    {
        if(millis > fmillis) return false;
        else if(millis >= ci->lastevent)
        {
            ci->lastevent = millis;
            process(ci);
        }
        return true;
    }

    void flushevents(clientinfo *ci, int millis)
    {
        while(ci->events.length())
        {
            gameevent *ev = ci->events[0];
            if(ev->flush(ci, millis))
            {
                ASSERT(ev == ci->events[0]);
                delete ci->events.remove(0);
            }
            else break;
        }
    }

    void processevents()
    {
        loopv(clients)
        {
            clientinfo *ci = clients[i];
            if(curtime>0 && ci->state.quadmillis) ci->state.quadmillis = max(ci->state.quadmillis-curtime, 0);
            flushevents(ci, gamemillis);
        }
    }

    void cleartimedevents(clientinfo *ci)
    {
        int keep = 0;
        loopv(ci->events)
        {
            if(ci->events[i]->keepable())
            {
                if(keep < i)
                {
                    for(int j = keep; j < i; j++) delete ci->events[j];
                    ci->events.remove(keep, i - keep);
                    i = keep;
                }
                keep = i+1;
                continue;
            }
        }
        while(ci->events.length() > keep) delete ci->events.pop();
        ci->timesync = false;
    }
    
    void updateEffects()
    {
        loopv(clients)
        {
            WeaponEffect newEffects = WE_NONE;
            loopvj(clients[i]->effects)
            {
                if(clients[i]->effects[j].endTime <= gamemillis)
                {
                    
                }
                else
                {
                    newEffects |= clients[i]->effects[j].type;
                }
            }

            if(newEffects != clients[i]->state.effects)
            {
                clients[i]->state.effects = newEffects;
                sendfnear(clients[i]->state.o, RPG_NEAR_RADIUS, 1, -1, "ri3", N_EFFECT, clients[i]->clientnum, clients[i]->state.effects);
            }
            // Magi AoE (Nov 29): Blizzard slow. The server has no
            // per-instance speed to reduce — gamestate carries no
            // maxspeed (physent's 100 is a client-side default), and
            // monster speed comes from the monster type's classInfo —
            // so the slow is enforced CLIENT-side: N_EFFECT above tells
            // the client the target has WE_SLOWED, and fpsent::
            // updateEffects() cuts maxspeed by RPG_SLOW_PCT (game.h).
            // Players are slowed; monsters carry the effect but their
            // server-side AI speed is unchanged (3%, marginal by design).
        }
    }


    // --- RPG: environmental damage - breath/drowning + fall damage
    // (Dec 26, Ed-approved WoW adaptation; tuning in rpg/envdamage.h) ---
    // Server-authoritative: the server owns breath, drowning ticks and
    // fall damage, and applies them through dodamage() with the victim
    // as actor (self-damage: no PvP gate, no armor/PvP-gear mitigation,
    // death/respawn/frags take the normal suicide path). Humans only;
    // bots/monsters are exempt (BG bots do not drown or take fall
    // damage - documented limit).
    //
    // Water knowledge server-side: the standalone server compiles the
    // octree (lookupmaterial) but NOT the terrain layer or physics, so
    // octree MAT_WATER volumes are queried directly, while the terrain
    // water plane (Riverbend) is parsed from the map cfg's terrainwater
    // line on map load. Terrain height is not available server-side, so
    // terrain-water depth is surface-minus-feet, which is exactly what
    // breath (head under?) and the fall cushion (feet depth when the
    // fall is arrested) need. A terrainwater line in an exec'd cfg is
    // not followed (Riverbend declares it in its own cfg).
    static bool env_tw_active = false;
    static float env_tw_level = 0, env_tw_ox = 0, env_tw_oy = 0, env_tw_sx = 0, env_tw_sy = 0;
    static const float ENV_EYEHEIGHT = 14.0f; // capsule eyeheight (ents.h default); server has no per-model table

    static void rpg_env_loadmapwater()
    {
        env_tw_active = false;
        if(!smapname[0]) return;
        string cfgpath;
        formatstring(cfgpath)("packages/base/%s.cfg", smapname);
        char *cfg = loadfile(cfgpath, NULL);
        if(!cfg)
        {
            formatstring(cfgpath)("packages/%s.cfg", smapname);
            cfg = loadfile(cfgpath, NULL);
        }
        if(!cfg) return;
        // Scan line starts for: terrainwater level [ox oy sx sy ...]
        // (terrainwaterdeep is the movement rule, not the plane.)
        for(char *line = cfg; *line; )
        {
            char *eol = strchr(line, '\n');
            if(eol) *eol = '\0';
            char *p = line;
            while(*p == ' ' || *p == '\t' || *p == '\r') p++;
            if(!strncmp(p, "terrainwater", 12) && (p[12] == ' ' || p[12] == '\t'))
            {
                float level = 0, ox = 0, oy = 0, sx = 0, sy = 0;
                int n = sscanf(p + 12, "%f %f %f %f %f", &level, &ox, &oy, &sx, &sy);
                if(n >= 1)
                {
                    env_tw_level = level;
                    if(n >= 5 && sx > 0 && sy > 0)
                    {
                        env_tw_ox = ox; env_tw_oy = oy; env_tw_sx = sx; env_tw_sy = sy;
                    }
                    else
                    {
                        // No bounds in cfg: client defaults to terrain
                        // bounds, which the server cannot know; treat
                        // the plane as unbounded (documented limit).
                        env_tw_ox = env_tw_oy = -1e9f;
                        env_tw_sx = env_tw_sy = 2e9f;
                    }
                    env_tw_active = true;
                }
            }
            if(!eol) break;
            line = eol + 1;
        }
        delete[] cfg;
        if(env_tw_active)
            conoutf("rpg: env: terrain water [%s] level %.1f bounds (%.0f,%.0f) %.0fx%.0f",
                    smapname, env_tw_level, env_tw_ox, env_tw_oy, env_tw_sx, env_tw_sy);
    }

    // Water state at a feet position (server N_POS convention):
    // returns true if the feet are in water, fills depth (surface
    // above feet, >0) and headsub (head point underwater - the
    // breath rule). Octree water and terrain water are combined.
    static bool rpg_env_water(const vec &feet, float &depth, bool &headsub)
    {
        depth = 0;
        headsub = false;
        bool inwater = false;
        if(env_tw_active &&
           feet.x >= env_tw_ox && feet.x <= env_tw_ox + env_tw_sx &&
           feet.y >= env_tw_oy && feet.y <= env_tw_oy + env_tw_sy)
        {
            if(feet.z < env_tw_level)
            {
                inwater = true;
                depth = max(depth, env_tw_level - feet.z);
            }
            if(feet.z + ENV_EYEHEIGHT < env_tw_level) headsub = true;
        }
        // Octree water volume (world maps with material water). Safe
        // with no octree loaded: worldsize 0 makes lookupmaterial
        // return MAT_AIR.
        vec head(feet.x, feet.y, feet.z + ENV_EYEHEIGHT);
        if((lookupmaterial(head) & MATF_VOLUME) == MAT_WATER) headsub = true;
        vec probe(feet.x, feet.y, feet.z + 1.0f);
        if((lookupmaterial(probe) & MATF_VOLUME) == MAT_WATER)
        {
            inwater = true;
            // Depth: scan up to the surface, capped past the deep
            // threshold (exact depth beyond it changes nothing).
            float d = 1.0f;
            while(d < rpg::env::FALL_WATER_DEEP_U + 8.0f)
            {
                probe.z = feet.z + d + 2.0f;
                if((lookupmaterial(probe) & MATF_VOLUME) != MAT_WATER) break;
                d += 2.0f;
            }
            depth = max(depth, d);
        }
        return inwater;
    }

    static void rpg_env_sendbreath(clientinfo *ci, bool submerged)
    {
        sendf(ci->clientnum, 1, "ri4", N_RPG_BREATH,
              ci->breathms, rpg::env::BREATH_MAX_MS, submerged ? 1 : 0);
        ci->envbreathsent = ci->breathms;
        ci->envsubsent = submerged;
    }

    // Breath/drowning tick (100ms cadence from serverupdate). Breath
    // drains only with the head underwater, refills 3x at the surface;
    // at zero, drowning ticks 10% max HP/sec through dodamage().
    static void rpg_env_tick()
    {
        static int env_lasttick = 0;
        if(totalmillis - env_lasttick < 100) return;
        env_lasttick = totalmillis;
        if(!rpg::mapactive(smapname)) return;
        loopv(clients)
        {
            clientinfo *ci = clients[i];
            if(ci->state.ai.type != ai::AI_TYPE_NONE) continue;
            if(ci->connectionState != CONNECTION_STATE_CONNECTED) continue;
            if(ci->state.state != CS_ALIVE || ci->state.health <= 0)
            {
                // Dead/spectator: breath resets for respawn, HUD hides.
                ci->breathms = rpg::env::BREATH_MAX_MS;
                ci->envdrownacc = 0;
                ci->envfalling = false;
                ci->envlasttick = totalmillis;
                if(ci->envbreathsent != ci->breathms || ci->envsubsent)
                    rpg_env_sendbreath(ci, false);
                continue;
            }
            int dt = ci->envlasttick ? totalmillis - ci->envlasttick : 0;
            ci->envlasttick = totalmillis;
            if(dt < 0) dt = 0;
            if(dt > 500) dt = 500; // server hitch: do not drain a lump
            float depth = 0;
            bool headsub = false;
            rpg_env_water(ci->state.o, depth, headsub);
            ci->breathms = rpg::env::breathstep(ci->breathms, headsub, dt);
            if(headsub && ci->breathms <= 0)
            {
                ci->envdrownacc += dt;
                while(ci->envdrownacc >= rpg::env::DROWN_TICK_MS &&
                      ci->state.state == CS_ALIVE && ci->state.health > 0)
                {
                    ci->envdrownacc -= rpg::env::DROWN_TICK_MS;
                    int dmg = rpg::env::drowndamage(ci->state.maxhealth);
                    rpg::notecombat(ci->name, totalmillis); // no regen while drowning
                    conoutf("rpg: env: '%s' drowning tick %d (hp %d/%d)",
                            ci->name, dmg, ci->state.health, ci->state.maxhealth);
                    fflush(stdout);
                    dodamage(ci, ci, dmg, WEAP_FIST, vec(0, 0, 0), false, game::SUICIDE_TYPE_DROWN);
                }
            }
            else ci->envdrownacc = 0;
            // Sync the meter while it moves; quiet at full/surface.
            if(ci->envbreathsent < 0 || headsub != ci->envsubsent ||
               ((ci->breathms < rpg::env::BREATH_MAX_MS || ci->envbreathsent != ci->breathms) &&
                (abs(ci->breathms - ci->envbreathsent) >= 200 ||
                 ci->breathms <= 0 || ci->breathms >= rpg::env::BREATH_MAX_MS)))
                rpg_env_sendbreath(ci, headsub);
        }
    }

    // Fall tracking from the 30Hz N_POS stream (feet pos + physstate).
    // Peak feet z is tracked while the client reports PHYS_FALL;
    // landing is the first grounded physstate after that. Deep water
    // (>= FALL_WATER_DEEP_U at the feet) arrests the fall with no
    // damage; shallow water cushions by depth (envdamage.h). A
    // position discontinuity (teleport/respawn/map change) resets
    // the peak, so falling after a teleport counts from the exit.
    static void rpg_env_postrack(clientinfo *cp, const vec &pos, int physstate)
    {
        if(!cp || cp->state.ai.type != ai::AI_TYPE_NONE) return;
        if(!rpg::mapactive(smapname)) return;
        if(cp->state.state != CS_ALIVE || cp->state.health <= 0)
        {
            cp->envfalling = false;
            cp->envhavepos = false;
            return;
        }
        if(cp->envhavepos)
        {
            int dt = totalmillis - cp->envlastposms;
            float maxdist = 30.0f + (dt > 0 ? dt*1.0f : 0.0f); // 1000u/s + slack
            if(pos.dist(cp->envlastpos) > maxdist) cp->envfalling = false;
        }
        cp->envlastpos = pos;
        cp->envlastposms = totalmillis;
        cp->envhavepos = true;
        if(physstate == PHYS_FLOAT) { cp->envfalling = false; return; }
        float depth = 0;
        bool headsub = false;
        bool inwater = rpg_env_water(pos, depth, headsub);
        if(physstate == PHYS_FALL)
        {
            if(inwater && depth >= rpg::env::FALL_WATER_DEEP_U)
            {
                cp->envfalling = false; // deep water save
                return;
            }
            if(!cp->envfalling)
            {
                cp->envfalling = true;
                cp->envfallpeak = pos.z;
            }
            else if(pos.z > cp->envfallpeak) cp->envfallpeak = pos.z;
            return;
        }
        // Grounded (slide/slope/floor/step/bounce): landing.
        if(cp->envfalling)
        {
            cp->envfalling = false;
            float fall = cp->envfallpeak - pos.z;
            int dmg = rpg::env::falldamage(cp->state.maxhealth, fall,
                                           inwater ? depth : 0.0f);
            if(dmg > 0)
            {
                rpg::notecombat(cp->name, totalmillis); // no regen off a fall
                conoutf("rpg: env: '%s' fall %.0fu (water depth %.0f) damage %d (hp %d/%d)",
                        cp->name, fall, inwater ? depth : 0.0f, dmg,
                        cp->state.health, cp->state.maxhealth);
                fflush(stdout);
                dodamage(cp, cp, dmg, WEAP_FIST, vec(0, 0, 0), false, game::SUICIDE_TYPE_ENVFALL);
            }
        }
    }

    void bgmapsync_tick(); // BG map auto-sync retry/hold timer, defined with bgmapsync_check below

    void serverupdate()
    {
        bgmapsync_tick();
        // DIAGNOSTIC (v0.1.67, throttled Dec 26): same as ai.cpp -
        // bracket the server frame start/end. If the log ends with
        // "server update start" and no "server update done", the crash is
        // inside serverupdate (regen/projectiletick/dottick/bg_tick/loot/
        // mana/ambient/behavior/autosave); if both fire, it is after the
        // server frame (client frame or message processing). The bracket
        // used to fire 1/sec; diaglog() is printf+fflush+fopen/fclose per
        // line, so x7 dedicated servers that was constant journal/file
        // churn (plausible lag contributor). Now the bracket is a 60s
        // heartbeat and a slow frame (>=50ms, at most 1/sec) logs its
        // duration instead, which is the lag evidence actually wanted.
        static int diag_srv_last = 0, diag_srv_slow_last = 0;
        bool diag_srv_log = totalmillis - diag_srv_last >= 60000;
        enet_uint32 diag_srv_start = enet_time_get();
        if(diag_srv_log) { diag_srv_last = totalmillis; diaglog("rpg: server update start"); }
        // --- RPG: Shattered Shield persistence (milestone steps 1+2, additive; see src/rpg) ---
        // --- RPG: Shattered Shield ability layer (milestone step 3, additive; see src/rpg) ---
        rpg::regen(totalmillis); // session mana regen; cheap, runs every tick
        {   // Godot 20/21/22/26: fixed 20Hz systems tick (triggers/groups/deferred frees)
            rpg::systems::occupant occ[64]; int nocc = 0;
            loopv(clients) { clientinfo *cq = clients[i];
                if(cq->state.ai.type != ai::AI_TYPE_NONE || cq->state.state != CS_ALIVE || nocc >= 64) continue;
                occ[nocc].id = cq->clientnum; occ[nocc].name = cq->name;
                occ[nocc].x = cq->state.o.x; occ[nocc].y = cq->state.o.y; occ[nocc].z = cq->state.o.z; nocc++; }
            rpg::systems::tick(totalmillis, occ, nocc);
        }
        // --- RPG: projectile spells (Oct 21, additive) ---
        rpg_projectiletick(); // moves bolts, applies hits/fizzles; no-op when empty
        // --- RPG: damage-over-time (v0.1.8, additive) ---
        rpg_dottick(); // ticks poison/bleed; no-op when empty
        // --- RPG: Magi AoE (Nov 29, additive) ---
        rpg_aoetick(); // lands delayed bursts, ticks lingering zones; no-op when empty
        rpg_env_tick(); // breath/drowning (Dec 26); fall damage tracks in the N_POS handler
        rpg_gathertick(); // gathering/mining channels + node rotation (Dec 29)
        // --- Battlegrounds (v0.1.40): queue + start-countdown tick ---
        bg_tick();
        rpg_patroltick(); // NPC patrol (Dec 16): town knight loop, talk-hold
        rpg_invite_tick(); // group/clan invite expiry (Dec 29)
#ifdef STANDALONE
        rpg_gm_tick(); // GM bridge: dedicated server only. Client embeds a local
                       // server; ticking there retries 127.0.0.1 on the player's
                       // PC and spams the System tab (Dec 12).
#endif
        // --- RPG: Shattered Shield inventory (milestone step 4, additive; see src/rpg) ---
        // Loot: server-validated walk-over pickup + expiry, RPG maps only.
        if(rpg::connected() && rpg::mapactive(smapname))
        {
            rpg::lootdrop drops[64];
            int nd = 0;
            rpg::getlootdrops(drops, 64, nd);
            if(nd > 0) loopv(clients)
            {
                clientinfo *cq = clients[i];
                if(cq->state.ai.type != ai::AI_TYPE_NONE || cq->state.state != CS_ALIVE) continue;
                int level = 1, xp = 0;
                if(!rpg::getstats(cq->name, level, xp)) continue;
                loopj(nd)
                {
                    vec delta(drops[j].x - cq->state.o.x, drops[j].y - cq->state.o.y, drops[j].z - cq->state.o.z);
                    if(delta.magnitude() <= rpg::LOOT_PICKUP_DIST)
                    {
                        // MMO phase 2 (Nov 27): loot ownership — only the
                        // owner or a party member may pick up; others are
                        // silently denied and the loop tries the next drop.
                        if(!rpg_lootcanpick(cq, drops[j].owner)) continue;
                        int id = drops[j].item, idx = drops[j].idx;
                        if(rpg::takeloot(idx) && rpg::additem(cq->name, rpg::item(id).id, 1))
                        {
                            sendfnear(vec(drops[j].x, drops[j].y, drops[j].z), RPG_NEAR_RADIUS, 1, -1, "ri2", N_RPG_UNLOOT, idx);
                            sendservmsgf("\f2%s \f7picks up \f2%s\f7.", cq->name, rpg::itemname(id));
                            conoutf("rpg: '%s' picks up %s (drop #%d)", cq->name, rpg::itemname(id), idx);
                            rpg_syncinv(cq);
                        }
                        break; // one pickup per client per tick
                    }
                }
            }
            int expired[64], nexp = 0;
            rpg::updateloot(totalmillis, expired, 64, nexp);
            loopi(nexp) sendf(-1, 1, "ri2", N_RPG_UNLOOT, expired[i]);
        }
        // mana push for the RPG HUD (once a second is plenty)
        if(rpg::connected())
        {
            static int rpg_lastmanapush = 0;
            if(totalmillis - rpg_lastmanapush >= 1000)
            {
                rpg_lastmanapush = totalmillis;
                loopv(clients)
                {
                    clientinfo *cq = clients[i];
                    if(cq->state.ai.type != ai::AI_TYPE_NONE) continue;
                    int mana = 0, maxmana = 0;
                    if(rpg::getmana(cq->name, mana, maxmana))
                        sendf(cq->clientnum, 1, "ri3", N_RPG_MANA, mana, maxmana);
                    // --- Crafting Phase 2: buff expiry (server clock, 1s cadence) ---
                    // Prune runs on any map (expiry is wall-clock); the HP-cap clamp
                    // below is RPG-map only so FPS maxhealth is never touched.
                    {
                        int expired[8]; int nexp = rpg::buffprune(cq->name, expired, 8);
                        loopi(nexp)
                        {
                            defformatstring(emsg)("%s buff has worn off.", rpg::attrname(expired[i]));
                            rpg_qmsg(cq, emsg);
                            conoutf("rpg: '%s' buff %s expired", cq->name, rpg::attrname(expired[i]));
                        }
                        if(nexp > 0 && rpg::mapactive(smapname))
                        {
                            int lvl = 1, xp = 0;
                            if(rpg::getstats(cq->name, lvl, xp))
                            {
                                int maxhp = rpg::stat_maxhp(lvl, rpg::buffbonus(cq->name, rpg::ATTR_VITALITY) + rpg::gearbonus(cq->name, rpg::ATTR_VITALITY)) + rpg::maxhpbonusvalue(cq->name);
                                if(cq->state.health > maxhp) { cq->state.health = maxhp; sendf(cq->clientnum, 1, "ri2", N_RPG_HP, cq->state.health); conoutf("rpg: '%s' vitality expiry clamped HP to %d", cq->name, maxhp); }
                                if(cq->state.maxhealth != maxhp) { cq->state.maxhealth = maxhp; sendf(cq->clientnum, 1, "ri2", N_RPG_HPMAX, maxhp); }
                            }
                        }
                        if(nexp > 0) rpg_syncbuffs(cq); // bundle: expiry must clear the client's HUD icon promptly
                    }
                    // --- RPG: out-of-combat health regen (Oct 20 rule) ---
                    // After REGEN_DELAY_MS with no damage dealt or taken,
                    // health climbs at the slow regen rate back to full.
                    // Pushed per second (same cadence as mana) via N_RPG_HP,
                    // so the HUD orb tracks the server-authoritative value.
                    if(rpg::mapactive(smapname) && cq->state.state == CS_ALIVE && cq->state.health > 0 && cq->state.health < cq->state.maxhealth)
                    {
                        int lc = rpg::lastcombat(cq->name);
                        if(lc < 0 || totalmillis - lc >= rpg::REGEN_DELAY_MS)
                        {
                            int heal = max(rpg::REGEN_RATE_MIN, cq->state.maxhealth*rpg::REGEN_RATE_PCT/100);
                            cq->state.health = min(cq->state.maxhealth, cq->state.health + heal);
                            sendf(cq->clientnum, 1, "ri2", N_RPG_HP, cq->state.health);
                        }
                    }
                }
            }
        }
        // Party frames: hp/mana refresh on the same 1s cadence.
        if(rpg::connected() && !rpg_parties.empty())
        {
            static int rpg_lastpartypush = 0;
            if(totalmillis - rpg_lastpartypush >= 1000)
            {
                rpg_lastpartypush = totalmillis;
                loopv(rpg_parties) rpg_party_syncall(&rpg_parties[i]);
            }
        }
        // --- RPG: Shattered Shield ambient monster spawns (world map) ---
        rpg_ambienttick();
        rpg_behaviortick(); // RPG mob behaviour: leash/reset evaluation (Oct 20)
        static int rpg_lastautosave = 0;
        // Server stability (Nov 28): same wrong-map save as the
        // changemap loop above — while on a battleground map the 60s
        // flush would persist every human's position under the BG map
        // name. Skipped during matches; level/xp are write-through
        // (awardxp) so no progress persistence is lost, and the flush
        // resumes on rpg_01.
        if(totalmillis - rpg_lastautosave >= 60000 && !(bg_isbgmode(gamemode) && rpg::mapactive(smapname)))
        {
            rpg_lastautosave = totalmillis;
            loopv(clients)
            {
                clientinfo *ci = clients[i];
                if(ci->connectionState == CONNECTION_STATE_CONNECTED && ci->state.ai.type == ai::AI_TYPE_NONE)
                    rpg::savepos(ci->name, smapname, ci->state.o.x, ci->state.o.y, ci->state.o.z, 0.0f /* yaw: not on gamestate; reserved for later */);
            }
        }
        if(waitingForMapLoad)
        {
            int totalMapLoadTime = 0;
            int numLoadedMap = 0, numTotalClients = 0;
            loopv(clients)
            {
                // Server stability (Nov 28): only connected humans count
                // toward load completion; a still-connecting client has
                // not loaded the map and must not hold the wait to the
                // timeout path.
                if(clients[i] && clients[i]->connectionState == CONNECTION_STATE_CONNECTED && clients[i]->state.ai.type == ai::AI_TYPE_NONE)
                {
                    if(clients[i]->maploaded)
                    {
                        totalMapLoadTime += clients[i]->maploaded;
                        numLoadedMap++;
                    }
                    numTotalClients ++;
                }
            }

            // everyone is done loading or we reached the threshold (avg + 5 sec)
            if(numLoadedMap == numTotalClients || (numLoadedMap > 1 && totalmillis >= totalMapLoadTime/numLoadedMap + 5000))
            {
                sendservmsg(numLoadedMap == numTotalClients ? "All clients loaded the map" : "Some clients were too slow, starting the match anyway.");
                pausegame(false);
                waitingForMapLoad = false;
                // Battlegrounds (v0.1.40): match changemap finished
                // loading -> 10s start countdown with the game paused
                // (timer starts when play starts: gamemillis is frozen
                // while paused). Cleared unconditionally so a failed
                // match changemap cannot arm a later unrelated load.
                if(bg_match_starting)
                {
                    bg_match_starting = false;
                    if(bg_isbgmode(gamemode) && rpg::mapactive(smapname) && !bg_match_active)
                    {
                        // Changemap fallback only (assigned map was not
                        // preloaded): bots fill here, at load
                        // completion, on the BG map itself where
                        // addai() assigns proper teams. The normal
                        // join activates in place in bg_tick instead,
                        // with the bots already present during load.
                        bg_activate_match();
                        bg_start_countdown();
                    }
                }
            }
        }

        if(shouldstep && !gamepaused)
        {
            gamemillis += curtime;

            if(m_demo) readdemo(); 
            else if(!m_timed || gamemillis < gamelimit)
            {
                processevents();
                aiman::doresetai(); // apply any AI reset deferred from inside event processing
                if(curtime)
                {
                    loopv(sents) if(sents[i].spawntime) // spawn entities when timer reached
                    {
                        int oldtime = sents[i].spawntime;
                        sents[i].spawntime -= curtime;
                        if(sents[i].spawntime<=0)
                        {
                            sents[i].spawntime = 0;
                            sents[i].spawned = true;
                            sendf(-1, 1, "ri2", N_ITEMSPAWN, i);
                        }
                        else if(sents[i].spawntime<=10000 && oldtime>10000 && (sents[i].type==I_QUAD))
                        {
                            sendf(-1, 1, "ri2", N_ANNOUNCE, sents[i].type);
                        }
                    }
                }
                aiman::checkai();
                updateEffects();
                if(smode) smode->update();
            }
        }

        if(smode) smode->updateRaw();

        while(bannedips.length() && bannedips[0].expire-totalmillis <= 0) bannedips.remove(0);
        loopv(connects) if(totalmillis-connects[i]->connectmillis>(connects[i]->account[0] ? 30*60000 : 60000)) disconnect_client(connects[i]->clientnum, DISC_TIMEOUT); // WoW-style menu timeout (Ed, Dec 12): 60s anonymous pre-login, 30 min after account login at menus/character select


        if(nextexceeded && gamemillis > nextexceeded && (!m_timed || gamemillis < gamelimit))
        {
            nextexceeded = 0;
            loopvrev(clients)
            {
                clientinfo &c = *clients[i];
                if(c.state.ai.type != ai::AI_TYPE_NONE) continue;
                if(c.checkexceeded()) disconnect_client(c.clientnum, DISC_MSGERR);
                else c.scheduleexceeded();
            }
        }

        if(shouldcheckteamkills) checkteamkills();

        if(shouldstep && !gamepaused)
        {
            if(m_timed && smapname[0] && gamemillis-curtime>0) checkintermission();
            if(interm > 0 && gamemillis>interm)
            {
                if(demorecord) enddemorecord();
                    interm = -1;
                // Battlegrounds (v0.1.40): a finished battleground
                // returns everyone to the RPG world instead of the
                // vote flow (the client spawns in front of Abbott).
                if(bg_match_active)
                {
                    bg_match_active = false;
                    if(bg_isinstance())
                    {
                        // Battleground instances (Step D): the match ends
                        // here, but the players go home. Redirect them back
                        // to the world server instead of changemapping this
                        // instance onto rpg_01. Embers were already banked
                        // by checkintermission before the scoreboard. The
                        // instance stays on its BG map, idle, ready for
                        // the next assignment.
                        bg_redirect_to_world();
                        bg_reset_match();
                    }
                    else changemap("rpg_01", 16);
                }
                else checkvotes(true);
            }
        }

        loopv(clients) if (clients[i]->state.onfire)
        {
            gamestate &gs = clients[i]->state;
            int burnmillis = gamemillis-gs.burnmillis;
            // MMO hardening (Nov 27): fireattacker is a raw pointer that
            // can dangle if the attacker disconnects (or its bot is
            // deleted) while the victim is still burning. Validate it is
            // still a live, connected client before touching it; a stale
            // attacker ends the burn. (The disconnect sweep in
            // clientdisconnect clears the common case promptly; this guard
            // is the backstop for every other teardown path.)
            clientinfo *fa = NULL;
            if(gs.fireattacker) loopvj(clients) if(clients[j] == gs.fireattacker && clients[j]->connectionState == CONNECTION_STATE_CONNECTED) { fa = clients[j]; break; }
            if(!fa)
            {
                gs.onfire = false;
                gs.fireattacker = NULL;
                sendfnear(clients[i]->state.o, RPG_NEAR_RADIUS, 1, -1, "ri5", N_SETONFIRE, clients[i]->clientnum, clients[i]->clientnum, WEAP_FLAMEJET, 0);
                continue;
            }
            if (gs.state == CS_ALIVE && gamemillis-gs.lastburnpain >= clamp(burnmillis, 200, 1000))
            {
                int damage = min(WEAP(WEAP_FLAMEJET,damage)*1000/max(burnmillis, 1000), gs.health)*(fa->state.quadmillis? 4: 1);
                dodamage(clients[i], fa, damage, WEAP_FLAMEJET);
                gs.lastburnpain = gamemillis;
            }

            if (burnmillis > 4000)
            {
                gs.onfire = false;
                gs.fireattacker = NULL;
                sendfnear(clients[i]->state.o, RPG_NEAR_RADIUS, 1, -1, "ri5", N_SETONFIRE, fa->clientnum, clients[i]->clientnum, WEAP_FLAMEJET, 0);
            }
        }

        if(diag_srv_log) { diaglog("rpg: server update done"); }
        else
        {
            enet_uint32 diag_srv_ms = enet_time_get() - diag_srv_start;
            if(diag_srv_ms >= 50 && totalmillis - diag_srv_slow_last >= 1000)
            {
                diag_srv_slow_last = totalmillis;
                diaglog("rpg: server update slow %ums", (uint)diag_srv_ms);
            }
        }
        shouldstep = clients.length() > 0;
    }

    void forcespectator(clientinfo *ci)
    {
        if(ci->state.state==CS_ALIVE) suicide(ci);
        if(smode) smode->leavegame(ci);
        ci->state.state = CS_SPECTATOR;
        ci->state.timeplayed += lastmillis - ci->state.lasttimeplayed;
        if(!ci->local && (!ci->privilege || ci->warned)) aiman::removeai(ci);
        sendf(-1, 1, "ri3", N_SPECTATOR, ci->clientnum, 1);
    }

    struct crcinfo
    {
        int crc, matches;

        crcinfo() {}
        crcinfo(int crc, int matches) : crc(crc), matches(matches) {}

        static bool compare(const crcinfo &x, const crcinfo &y) { return x.matches > y.matches; }
    };
    VAR(modifiedmapspectator, 0, 0, 2);

    static void freebgsync(ENetPacket *packet)
    {
        loopv(clients)
        {
            clientinfo *ci = clients[i];
            if(ci->bgsyncpacket == packet) ci->bgsyncpacket = NULL;
        }
    }

    // BG map auto-sync (protocol 289, Dec 29, Ed): the client reports
    // its battleground map bundle hash after loading the map; on a
    // mismatch (stale/missing map files from a skipped patch) push
    // the server's exact bundle on channel 2 and let the client
    // reload in place. Spawning is held while the hash is unknown
    // or a push is outstanding, always with a timeout fallback and
    // a player message. Max 3 pushes per client per map, >=10s
    // apart (real retry timer in serverupdate); manual /getmap in
    // a battleground forces a fresh push. Battleground maps only,
    // connected human clients only. Every decision is logged loud:
    // who, what map, both hashes.
    static const int BGSYNC_MAXATTEMPTS = 3;
    static const int BGSYNC_RETRYMS = 10000;
    static const int BGSYNC_HOLDMS = 45000; // push outstanding hold cap

    bool bgmapsync_syncing(clientinfo *ci)
    {
        return ci && ci->bgsyncholduntil && totalmillis < ci->bgsyncholduntil &&
               rpg::bgmap(smapname) && !ci->local && ci->state.ai.type == ai::AI_TYPE_NONE;
    }

    // Push the server bundle to one client. Returns false when the
    // server bundle itself is broken (logged loud, hold released so
    // the player is not stuck for a server-side problem).
    bool bgmapsync_push(clientinfo *ci)
    {
        std::vector<bgmapsync::bundlefile> files;
        std::string err;
        if(!bgmapsync::collect(smapname, files, err))
        {
            conoutf(CON_ERROR, "bgmapsync: cannot build server bundle for %s: %s", smapname, err.c_str());
            ci->bgsyncholduntil = 0;
            return false;
        }
        for(size_t i = 0; i < files.size(); i++) if(!files[i].present)
        {
            conoutf(CON_ERROR, "bgmapsync: server bundle for %s is missing %s, not pushing",
                    smapname, files[i].relpath.c_str());
            ci->bgsyncholduntil = 0;
            return false;
        }
        uint serverhash = bgmapsync::bundlehash(files);
        std::vector<uchar> payload;
        bgmapsync::serialize(files, payload);
        bgmapsync::memstream ms(payload);
        ENetPacket *packet = sendfile(ci->clientnum, 2, &ms, "riisi",
                                      N_BG_MAPSYNC, 1, smapname, (int)serverhash);
        if(!packet)
        {
            conoutf(CON_ERROR, "bgmapsync: sendfile to %s (%i) failed for %s",
                    colorname(ci), ci->clientnum, smapname);
            return false;
        }
        packet->freeCallback = freebgsync;
        ci->bgsyncpacket = packet;
        copystring(ci->bgsyncmap, smapname);
        ci->bgsyncattempts++;
        ci->bgsynclastpush = totalmillis ? totalmillis : 1;
        ci->bgsyncretryat = 0;
        // Hold spawning while the download + reload runs, capped so
        // a client that never reports back still spawns eventually.
        ci->bgsyncholduntil = totalmillis + BGSYNC_HOLDMS;
        conoutf("bgmapsync: pushing %s bundle to %s (%i): attempt %d/%d, %d files, %d bytes, hash %08x",
                smapname, colorname(ci), ci->clientnum,
                ci->bgsyncattempts, BGSYNC_MAXATTEMPTS,
                (int)files.size(), (int)payload.size(), serverhash);
        sendf(ci->clientnum, 1, "ris", N_SERVMSG, "Updating battleground map from server...");
        return true;
    }

    void bgmapsync_check(clientinfo *ci, const char *map, uint clienthash)
    {
        if(!ci || !map || !rpg::bgmap(map)) return;
        if(ci->local || ci->state.ai.type != ai::AI_TYPE_NONE) return;
        if(strcmp(map, smapname))
        {
            conoutf("bgmapsync: %s (%i) reported %s but server map is %s, ignoring",
                    colorname(ci), ci->clientnum, map, smapname);
            return;
        }
        std::vector<bgmapsync::bundlefile> files;
        std::string err;
        if(!bgmapsync::collect(smapname, files, err))
        {
            conoutf(CON_ERROR, "bgmapsync: cannot build server bundle for %s: %s", smapname, err.c_str());
            ci->bgsyncholduntil = 0;
            return;
        }
        for(size_t i = 0; i < files.size(); i++) if(!files[i].present)
        {
            conoutf(CON_ERROR, "bgmapsync: server bundle for %s is missing %s, not pushing",
                    smapname, files[i].relpath.c_str());
            ci->bgsyncholduntil = 0;
            return;
        }
        uint serverhash = bgmapsync::bundlehash(files);
        conoutf("bgmapsync: %s (%i) map %s client hash %08x server hash %08x",
                colorname(ci), ci->clientnum, smapname, clienthash, serverhash);
        if(clienthash == serverhash)
        {
            ci->bgsyncholduntil = 0;
            ci->bgsyncretryat = 0;
            ci->bgsyncattempts = 0;
            ci->bgsyncgaveup = false;
            return;
        }
        // Mismatch (client hash 0 = client could not hash its files).
        if(strcmp(ci->bgsyncmap, smapname)) { ci->bgsyncattempts = 0; ci->bgsyncgaveup = false; }
        if(ci->bgsyncgaveup || ci->bgsyncattempts >= BGSYNC_MAXATTEMPTS)
        {
            if(!ci->bgsyncgaveup)
            {
                ci->bgsyncgaveup = true;
                conoutf(CON_ERROR, "bgmapsync: %s (%i) still mismatched on %s after %d pushes, giving up",
                        colorname(ci), ci->clientnum, smapname, ci->bgsyncattempts);
                sendf(ci->clientnum, 1, "ris", N_SERVMSG,
                      "Battleground map update failed. You can still play; try /getmap to retry the download.");
            }
            ci->bgsyncholduntil = 0;
            ci->bgsyncretryat = 0;
            return;
        }
        if(ci->bgsyncpacket)
        {
            conoutf("bgmapsync: %s (%i) bundle push already in flight", colorname(ci), ci->clientnum);
            return;
        }
        int since = totalmillis - ci->bgsynclastpush;
        if(ci->bgsynclastpush && since < BGSYNC_RETRYMS)
        {
            ci->bgsyncretryat = ci->bgsynclastpush + BGSYNC_RETRYMS;
            ci->bgsyncholduntil = max(ci->bgsyncholduntil, ci->bgsyncretryat + BGSYNC_HOLDMS);
            conoutf("bgmapsync: %s (%i) retry for %s scheduled in %dms (attempt %d/%d)",
                    colorname(ci), ci->clientnum, smapname,
                    ci->bgsyncretryat - totalmillis, ci->bgsyncattempts + 1, BGSYNC_MAXATTEMPTS);
            return;
        }
        bgmapsync_push(ci);
    }

    // Retry timer + hold expiry, ticked from serverupdate.
    void bgmapsync_tick()
    {
        if(!rpg::bgmap(smapname)) return;
        loopv(clients)
        {
            clientinfo *ci = clients[i];
            if(ci->local || ci->state.ai.type != ai::AI_TYPE_NONE) continue;
            if(ci->bgsyncretryat && totalmillis >= ci->bgsyncretryat)
            {
                ci->bgsyncretryat = 0;
                if(!ci->bgsyncgaveup && ci->bgsyncattempts < BGSYNC_MAXATTEMPTS &&
                   !strcmp(ci->bgsyncmap, smapname) && !ci->bgsyncpacket)
                {
                    conoutf("bgmapsync: retry timer firing for %s (%i) on %s",
                            colorname(ci), ci->clientnum, smapname);
                    bgmapsync_push(ci);
                }
            }
            if(ci->bgsyncholduntil && totalmillis >= ci->bgsyncholduntil)
            {
                ci->bgsyncholduntil = 0;
                conoutf("bgmapsync: spawn hold timed out for %s (%i) on %s, releasing",
                        colorname(ci), ci->clientnum, smapname);
                sendf(ci->clientnum, 1, "ris", N_SERVMSG,
                      "Battleground map check timed out; spawning with your current map. Try /getmap to download the server map.");
            }
        }
    }

    void checkmaps(int req = -1)
    {
        if(m_edit || !smapname[0]) return;
        vector<crcinfo> crcs;
        int total = 0, unsent = 0, invalid = 0;
        if(mcrc) crcs.add(crcinfo(mcrc, clients.length() + 1));
        loopv(clients)
        {
            clientinfo *ci = clients[i];
            if(ci->state.state==CS_SPECTATOR || ci->state.ai.type != ai::AI_TYPE_NONE) continue;
            if(bgmapsync_syncing(ci)) continue; // map bundle sync in flight: not a modified-map case
            total++;
            if(!ci->clientmap[0])
            {
                if(ci->mapcrc < 0) invalid++;
                else if(!ci->mapcrc) unsent++;
            }
            else
            {
                crcinfo *match = NULL;
                loopvj(crcs) if(crcs[j].crc == ci->mapcrc) { match = &crcs[j]; break; }
                if(!match) crcs.add(crcinfo(ci->mapcrc, 1));
                else match->matches++;
            }
        }
        if(!mcrc && total - unsent < min(total, 4)) return;
        crcs.sort(crcinfo::compare);
        string msg;
        loopv(clients)
        {
            clientinfo *ci = clients[i];
            if(ci->state.state==CS_SPECTATOR || ci->state.ai.type != ai::AI_TYPE_NONE || ci->clientmap[0] || ci->mapcrc >= 0 || (req < 0 && ci->warned) || bgmapsync_syncing(ci)) continue;
            formatstring(msg)("%s has modified map \"%s\"", colorname(ci), smapname);
            sendf(req, 1, "ris", N_SERVMSG, msg);
            if(req < 0) ci->warned = true;
        }
        if(crcs.length() >= 2) loopv(crcs)
        {
            crcinfo &info = crcs[i];
            if(i || info.matches <= crcs[i+1].matches) loopvj(clients)
            {
                clientinfo *ci = clients[j];
                if(ci->state.state==CS_SPECTATOR || ci->state.ai.type != ai::AI_TYPE_NONE || !ci->clientmap[0] || ci->mapcrc != info.crc || (req < 0 && ci->warned) || bgmapsync_syncing(ci)) continue;
                formatstring(msg)("%s has modified map \"%s\"", colorname(ci), smapname);
                sendf(req, 1, "ris", N_SERVMSG, msg);
                if(req < 0) ci->warned = true;
            }
        }
        if(req < 0 && modifiedmapspectator && (mcrc || modifiedmapspectator > 1)) loopv(clients)
        {
            clientinfo *ci = clients[i];
            if(!ci->local && ci->warned && ci->state.state != CS_SPECTATOR && !bgmapsync_syncing(ci)) forcespectator(ci);
        }
    }

    bool shouldspectate(clientinfo *ci)
    {
        return !ci->local && ci->warned && modifiedmapspectator && (mcrc || modifiedmapspectator > 1);
    }

    void unspectate(clientinfo *ci)
    {
        if(shouldspectate(ci)) return;
        ci->state.state = CS_DEAD;
        ci->state.respawn();
        ci->state.lasttimeplayed = lastmillis;
        aiman::addclient(ci);
        if(ci->clientmap[0] || ci->mapcrc) checkmaps();
        sendf(-1, 1, "ri3", N_SPECTATOR, ci->clientnum, 0);
        if(!hasmap(ci)) rotatemap(true);
    }

    void sendservinfo(clientinfo *ci)
    {
        int authMode = 0;
        if(serverpass[0])                       authMode |= 1 << 0;
        if(!ci->local && auth::serverCertificate)   authMode |= 1 << 1;

        sendf(ci->clientnum, 1, "ri5s", N_SERVINFO, ci->clientnum, PROTOCOL_VERSION, ci->sessionid, authMode, serverdesc);

        // TODO Note: we assume that the client will always receive N_AUTH_SERVER_HELLO AFTER N_SERVINFO due to the fact it's sending a file. Can we be so certain?
        if(!ci->local && auth::serverCertificate)
        {
            conoutf("Sending server authentication info to %i", ci->clientnum);
            ci->connectionState = CONNECTION_STATE_SERVER_HELLO;
            sendfile(ci->clientnum, 2, auth::serverCertificate, "ri", N_AUTH_SERVER_HELLO);
        }
    }

    void noclients()
    {
        bannedips.shrink(0);
        aiman::clearai();
    }

    void localconnect(int n)
    {
        clientinfo *ci = getinfo(n);
        ci->clientnum = ci->ownernum = n;
        ci->connectmillis = totalmillis;
        ci->sessionid = (rnd(0x1000000)*((totalmillis%10000)+1))&0xFFFFFF;
        ci->local = true;

        connects.add(ci);
        sendservinfo(ci);
    }

    void localdisconnect(int n)
    {
        if(m_demo) enddemoplayback();
        clientdisconnect(n);
    }

    int clientconnect(int n, uint ip)
    {
        clientinfo *ci = getinfo(n);
        ci->clientnum = ci->ownernum = n;
        ci->connectmillis = totalmillis;
        ci->sessionid = (rnd(0x1000000)*((totalmillis%10000)+1))&0xFFFFFF;

        connects.add(ci);
        if(!m_mp(gamemode)) return DISC_LOCAL;
        sendservinfo(ci);
        return DISC_NONE;
    }

    void clientdisconnect(int n)
    {
        clientinfo *ci = getinfo(n);
        if(ci && (ci->account[0] || ci->name[0])) conoutf("rpg: disconnect detail client %d account '%s' name '%s' state %d", n, ci->account, ci->name, ci->connectionState);
        if(ci->connectionState == CONNECTION_STATE_CONNECTED)
        {
            #ifdef SERVER
            if(lua::pushEvent("client.disconnect"))
            {
                lua_pushnumber(lua::L, ci->clientnum);
                lua_call(lua::L, 1, 0);
            }
            #endif

            if(ci->privilege) setmaster(ci, false, ci->clientnum);
            if(smode) smode->leavegame(ci, true);
            ci->state.timeplayed += lastmillis - ci->state.lasttimeplayed;
            // --- RPG: Shattered Shield persistence (milestone steps 1+2, additive; see src/rpg) ---
            rpg_gather_stop(ci, n, "disconnect", false); // mining: end channel, restore vwep
            rpg_gathersynced.erase(n);
            rpg::ondisconnect(ci->name, smapname, ci->state.o.x, ci->state.o.y, ci->state.o.z, 0.0f /* yaw: not on gamestate; reserved for later */);
            { // quest engine v2: drop any open dialogue session (talk state is never persisted)
                rpg_talksinit();
                loopi(MAXTALKSESSIONS) if(rpg_talks[i].clientnum == n) rpg_talks[i].clientnum = -1;
            }
            savescore(ci);
            // Party frames: a disconnect leaves the party (leader
            // promotes the next member); pending invites drop.
            if(ci->name[0])
            {
                loopvrev(rpg_parties)
                {
                    rpg_party &p = rpg_parties[i];
                    rpg_pslot_del(p.invites, p.ninvites, ci->name);
                    if(rpg_pslot_del(p.members, p.nmembers, ci->name))
                    {
                        if(p.nmembers <= 0) { rpg_parties.remove(i); continue; }
                        if(!strcmp(p.leader, ci->name)) copystring(p.leader, p.members[0]);
                        if(p.nmembers <= 1 && p.ninvites <= 0) rpg_party_prune(&p);
                        else rpg_party_syncall(&p);
                    }
                    else if(p.nmembers <= 1 && p.ninvites <= 0) rpg_party_prune(&p);
                }
            }
            sendf(-1, 1, "ri2", N_CDIS, n);
            clients.removeobj(ci);
            aiman::removeai(ci);
            // MMO hardening (Nov 27): ci may be the fireattacker of a
            // burning client. Clear the pointer now, before the slot is
            // reused, so the burn tick never reads a dangling (or
            // recycled) attacker. The burn loop's own guard is the
            // backstop for teardown paths that do not come through here
            // (e.g. bot deletion via aiman::deleteai).
            loopv(clients) if(clients[i]->state.fireattacker == ci)
            {
                clients[i]->state.fireattacker = NULL;
                clients[i]->state.onfire = false;
                sendfnear(clients[i]->state.o, RPG_NEAR_RADIUS, 1, -1, "ri5", N_SETONFIRE, clients[i]->clientnum, clients[i]->clientnum, WEAP_FLAMEJET, 0);
            }
            // MMO phase 2 (Nov 27): the disconnecting player's in-flight
            // projectiles and DoTs die with the session, so the
            // rpg_projfind liveness check stays defensive rather than
            // load-bearing. Removed bolts fizzle on clients (same message
            // as the tick's fizzle path); DoTs need no message. Only the
            // caster side is swept here: a bolt or DoT aimed AT the
            // disconnecting player is fizzled/removed by the tick itself
            // when its target lookup fails.
            int sweptproj = 0, sweptdots = 0, sweptaoes = 0;
            loopvrev(rpg_projectiles) if(rpg_projectiles[i].castercn == n)
            {
                sendfnear(rpg_projectiles[i].pos, RPG_NEAR_RADIUS, 1, -1, "ri2", N_RPG_PROJFIZZLE, rpg_projectiles[i].id);
                rpg_projectiles.remove(i);
                sweptproj++;
            }
            loopvrev(rpg_dots) if(rpg_dots[i].casterncn == n) { rpg_dots.remove(i); sweptdots++; }
            // Magi AoE (Nov 29): a disconnecting caster's zones / delayed
            // bursts end (broadcast AOEEND so clients drop the visuals).
            loopvrev(rpg_aoes) if(rpg_aoes[i].castercn == n)
            {
                sendfnear(rpg_aoes[i].pos, RPG_FAR_RADIUS, 1, -1, "ri2", N_RPG_AOEEND, rpg_aoes[i].id);
                rpg_aoes.remove(i);
                sweptaoes++;
            }
            if(sweptproj || sweptdots || sweptaoes) conoutf("rpg: disconnect sweep: client %d, %d projectiles + %d dots + %d aoes removed", n, sweptproj, sweptdots, sweptaoes);
            // v0.1.47 notes fix 6: the last human leaving a battleground
            // (L-leave disconnect, or closing the game mid-match) never
            // ran the queue-end cleanup, so bot rows leaked and the next
            // fill found every pool name blocked (zero bots). Delete the
            // match bots (rows included) once no human remains.
            if(bg_bots.length() > 0)
            {
                bool humansleft = false;
                // Server stability (Nov 28): only connected humans
                // count; a still-connecting client must not block the
                // bot-row cleanup when the last real human leaves.
                loopv(clients) if(clients[i] && clients[i]->connectionState == CONNECTION_STATE_CONNECTED && clients[i]->state.ai.type == ai::AI_TYPE_NONE && clients[i]->state.state != CS_SPECTATOR) { humansleft = true; break; }
                if(!humansleft)
                {
                    // Blocker 2 (Dec 8): a crash/close disconnect is not
                    // a clean bg_leave, so the last-human match-end never
                    // ran: the bots were deleted here but bg_match_active
                    // stayed true and, with no clients left, shouldstep
                    // went false and gamemillis froze, so checkintermission
                    // could never fire and the match never ended (rounds
                    // 1-2 stuck in_progress for 80+ min). End the match
                    // the same way bg_leave does for the last human.
                    // bg_reset_match clears bg_match_active, points and
                    // pending Embers, and deletes the bots itself.
                    if(bg_match_active && bg_isinstance()) bg_reset_match();
                    else bg_deletebots();
                }
            }
            if(!numclients(-1, false, true)) noclients(); // bans clear when server empties
            if(ci->local) checkpausegame();
        }
        else connects.removeobj(ci);
    }

    int reserveclients() { return 3; }

    vector<ipmask> gbans;

    void cleargbans()
    {
        gbans.shrink(0);
    }

    bool checkgban(uint ip)
    {
        loopv(gbans) if(gbans[i].check(ip)) return true;
        return false;
    }

    void addgban(const char *name)
    {
        ipmask ban;
        ban.parse(name);
        gbans.add(ban);

        loopvrev(clients)
        {
            clientinfo *ci = clients[i];
            if(ci->state.ai.type != ai::AI_TYPE_NONE || ci->local || ci->privilege >= PRIV_ADMIN) continue;
            if(checkgban(getclientip(ci->clientnum))) disconnect_client(ci->clientnum, DISC_IPBAN);
        }
    }

    int allowconnect(clientinfo *ci, const char *pwd = "")
    {
        if(ci->local) return DISC_NONE;
        if(!m_mp(gamemode)) return DISC_LOCAL;
        if(serverpass[0])
        {
            if(!checkpassword(ci, serverpass, pwd)) return DISC_PASSWORD;
            return DISC_NONE;
        }
        if(adminpass[0] && checkpassword(ci, adminpass, pwd)) return DISC_NONE;
        if(numclients(-1, false, true)>=maxclients) return DISC_MAXCLIENTS;
        uint ip = getclientip(ci->clientnum);
        loopv(bannedips) if(bannedips[i].ip==ip) return DISC_IPBAN;
        if(checkgban(ip)) return DISC_IPBAN;
        if(mastermode>=MM_PRIVATE && allowedips.find(ip)<0) return DISC_PRIVATE;
        return DISC_NONE;
    }

    bool allowbroadcast(int n)
    {
        clientinfo *ci = getinfo(n);
        return ci && ci->connectionState == CONNECTION_STATE_CONNECTED;
    }

    void receivefile(int sender, uchar *data, int len)
    {
        if(!m_edit || len > 4*1024*1024) return;
        clientinfo *ci = getinfo(sender);
        if(ci->state.state==CS_SPECTATOR && !ci->privilege && !ci->local) return;
        if(mapdata) DELETEP(mapdata);
        if(!len) return;
        mapdata = opentempfile("mapdata", "w+b");
        if(!mapdata) { sendf(sender, 1, "ris", N_SERVMSG, "failed to open temporary file for map"); return; }
        mapdata->write(data, len);
        sendservmsgf("[%s sent a map to server, \"/getmap\" to receive it]", colorname(ci));
    }

    void sendclipboard(clientinfo *ci)
    {
        if(!ci->lastclipboard || !ci->clipboard) return;
        bool flushed = false;
        loopv(clients)
        {
            clientinfo &e = *clients[i];
            if(e.clientnum != ci->clientnum && e.needclipboard - ci->lastclipboard >= 0)
            {
                if(!flushed) { flushserver(true); flushed = true; }
                sendpacket(e.clientnum, 1, ci->clipboard);
            }
        }
    }

    void finishConnect(clientinfo *ci)
    {
        if(m_demo) enddemoplayback();

        if(!hasmap(ci)) rotatemap(false);

        shouldstep = true;
        connects.removeobj(ci);
        clients.add(ci);

        ci->connectionState = CONNECTION_STATE_CONNECTED;
        ci->needclipboard = totalmillis ? totalmillis : 1;
        if(mastermode>=MM_LOCKED) ci->state.state = CS_SPECTATOR;
        ci->state.lasttimeplayed = lastmillis;

        const char *worst = m_teammode ? chooseworstteam(NULL, ci) : NULL;
        copystring(ci->team, worst ? worst : "good", MAXTEAMLEN+1);

        sendwelcome(ci);
        if(restorescore(ci)) sendresume(ci);
        sendinitclient(ci);

        aiman::addclient(ci);

        if(m_demo) setupdemoplayback();
        if(smode) smode->entergame(ci);

        // --- RPG: Shattered Shield persistence (milestone steps 1+2, additive; see src/rpg) ---
        // Account login (protocol 280): the load is bound to the
        // account owner "acct:<username>" (gated at N_CONNECT).
        // Bots never reach finishConnect.
        { defformatstring(owner)("acct:%s", ci->account); rpg::onconnect(ci->name, owner); }
        rpg_friendonline_push(ci); // Chat Phase B: friends see the login live
        // RPG character connect (Nov 15, Note 116/117 Warrior model):
        // the server is the authority on appearance. On a FRESH launch the
        // client is not connected yet when rpg_enterworld calls switchname,
        // so N_SWITCHNAME is never sent and the switch handler's re-resolve
        // never fires. Re-resolve the playermodel here too, from the
        // character's stored model dir, so the spawn/init messages carry the
        // right model on every connect. Without this the server keeps the
        // default/stale playermodel (0, Ranger) and its spawn/init messages
        // overwrite the client's correct model: the Warrior rendered as a
        // Ranger (weapon in the left hand, no Warrior armor).
        {
            char modeldir[64]; modeldir[0] = '\0';
            if(rpg::charmodel(ci->name, modeldir, sizeof(modeldir)) && modeldir[0])
            {
                int pm = rpg_modelidx(modeldir);
                if(pm >= 0)
                {
                    ci->state.playermodel = pm;
                    rpg_sendappear(ci, pm);
                }
                else conoutf("rpg: appear: model '%s' for '%s' not registered, keeping playermodel %d", modeldir, ci->name, ci->state.playermodel);
            }
            else conoutf("rpg: appear: no model dir for '%s', keeping playermodel %d", ci->name, ci->state.playermodel);
        }
        // --- RPG: Shattered Shield stats (milestone step 5, additive) ---
        // The inline spawn inside sendinitclient() ran BEFORE the character was
        // loaded, so a fresh connect on an RPG map left the client at the engine
        // default 90/90 HP while the sheet said Max HP 100. Re-apply the derived
        // HP now that the character is loaded, and sync the cap to the client.
        if(rpg::mapactive(smapname))
        {
            rpg_applyspawnhealth(ci);
            sendf(ci->clientnum, 1, "ri2", N_RPG_HPMAX, ci->state.maxhealth);
        }
        rpg_syncinv(ci); // push level/xp + inventory so the client sheet is right on connect
        // --- RPG: Shattered Shield inventory (milestone step 4, additive; see src/rpg) ---
        // Everyone learns this client's equipped weapon model; the newcomer learns everyone's.
        rpg_sendvwep(ci);
        rpg_sendarmor(ci);
        loopv(clients)
        {
            clientinfo *other = clients[i];
            if(other == ci) continue;
            const char *path = rpg::equippedvwep(other->name);
            sendf(ci->clientnum, 1, "riis", N_RPG_VWEP, other->clientnum, path ? path : "");
            // Nameplates (Dec 13): the newcomer learns everyone
            // else's clan name (their own went out via rpg_syncclan
            // in rpg_syncinv above).
            if(other->clanname[0]) sendf(ci->clientnum, 1, "riis", N_RPG_NAMEPLATE, other->clientnum, other->clanname);
            static const int aslots[6] = { rpg::SLOT_HEAD, rpg::SLOT_TORSO, rpg::SLOT_LEGS, rpg::SLOT_FEET, rpg::SLOT_CAPE, rpg::SLOT_SHOULDER };
            loopj(6)
            {
                const char *apath = rpg::equippedattach(other->name, aslots[j]);
                sendf(ci->clientnum, 1, "riiis", N_RPG_ARMOR, other->clientnum, aslots[j], apath ? apath : "");
            }
        }

        // Join flow (Ed, Dec 28 .224): a queue member who arrives
        // after the in-place activation loads into the paused
        // countdown with the bots already present (welcome snapshot).
        // Send the remaining countdown and force a point sync so
        // their HUD/banner state is correct from the first frame;
        // without this they saw no counter and no point chips until
        // the match went live.
        if(bg_isinstance() && bg_match_active)
        {
            if(bg_start_active)
            {
                int secs = max(1, (bg_start_until - totalmillis + 999)/1000);
                sendf(ci->clientnum, 1, "ri2", N_BG_START, secs);
            }
            if(m_koth || m_tff) bg_points_sync(true);
        }

        #ifdef SERVER
        if(false && lua::pushEvent("client.connect"))
        {
            lua_pushnumber(lua::L, ci->clientnum);
            lua_call(lua::L, 1, 0);
        }
        #endif
    }

    VAR(dbgnetwork, 0, 0, 1);
    void dumpReceivedPackage(int realSender, int chan, const packetbuf &p_)
    {
        if(chan == 0) return; //ignore N_POS
        ucharbuf p = p_;
        int sender = realSender;
        clientinfo *ci = sender>=0 ? getinfo(sender) : NULL, *cq = ci, *cm = ci;
        printf("%i(%i)[%i]->", sender, chan, ci ? ci->connectionState : -1);
        if(sender<0)
        {
            printf("<ignored: invalid client>");
        }
        else if(p_.packet->flags&ENET_PACKET_FLAG_UNSEQUENCED)
        {
            printf("<ignored: not sequenced>");
        }
        else if(chan > 2)
        {
            printf("<ignored: invalid channel>");
        }
        else
        {
            string str;
            int curmsg, type, rawtype;
            while((curmsg = p.length()) < p.maxlen) switch(type = checktype(rawtype = getint(p), ci))
            {
                case N_CONNECT:
                    getstring(str, p);
                    printf("<N_CONNECT[%i], %s", N_CONNECT, str);
                    getstring(str, p);
                    printf(" (pwd: %s mdl: %i pc: %i)>", str, getint(p), getint(p));
                    break;
                case N_TEXT:
                    getstring(str, p);
                    printf("<N_TEXT[%i], %s>", N_TEXT, str);
                    break;
                case N_SOUND:
                    printf("<N_SOUND[%i], %i>", N_TEXT, getint(p));
                    break;
                case N_GUNSELECT:
                    printf("<N_GUNSELECT[%i]: %i>", N_GUNSELECT, getint(p));
                    break;
                case N_SHOOT:
                {
                    int hits;
                    printf("<N_SHOOT[%i]: (id:%i millis:%i gun:%i from:[%i,%i,%i] to:[%i,%i,%i] hits[%i]:[", N_SHOOT, getint(p), getint(p), getint(p), getint(p), getint(p), getint(p), getint(p), getint(p), getint(p), hits = getint(p));
                    loopk(hits)
                    {
                        if(p.overread()) break;
                        printf("(target:%i lifesequence: %i dist:%i rays: %i headshot: %i dir:[%i,%i,%i]),", getint(p), getint(p), getint(p), getint(p), getint(p), getint(p), getint(p), getint(p));
                    }
                    int rays;
                    printf("] rays[%i]:[", rays = getint(p));
                    loopj(rays)
                    {
                        if(p.overread()) break;
                        printf("[%i,%i,%i],", getint(p), getint(p), getint(p));
                    }
                    printf("]>");
                }
                break;
                case N_EXPLODE:
                {
                    int hits;
                    printf("<N_EXPODE[%i]: (millis:%i gun:%i id:%i direct:%i hits[%i]:[", N_EXPLODE, getint(p), getint(p), getint(p), getint(p), hits = getint(p));
                    loopk(hits)
                    {
                        if(p.overread()) break;
                        printf("(target:%i lifesequence:%i dist:%i rays:%i headshot:%i dir:[%i, %i, %i])", getint(p), getint(p), getint(p), getint(p), getint(p), getint(p), getint(p), getint(p));
                    }
                    printf("]>");
                    break;
                }
                break;
                case N_TRYSPAWN:
                    printf("<N_TRYSPAWN[%i] (pc:%i pm:%i)>", N_TRYSPAWN, getint(p), getint(p));
                    break;
                case N_SPAWN:
                    printf("<N_SPAWN[%i]: (ls:%i gun:%i)>", N_SPAWN, getint(p), getint(p));
                    break;
                case N_SWITCHNAME:
                    getstring(str, p);
                    printf("<N_SWITCHNAME[%i]: %s>", N_SWITCHNAME, str);
                    break;
                case N_MAPCRC:
                    getstring(str, p);
                    printf("<N_MAPCRC[%i]: %s = %i>", N_MAPCRC, str, getint(p));
                    break;
                case N_BOTBALANCE:
                    printf("<N_BOTBALANCE[%i]: %i>", N_BOTBALANCE, getint(p));
                    break;
                case N_PING:
                    printf("<N_PING[%i]: %i>", N_PING, getint(p));
                    break;
                case N_CLIENTPING:
                    printf("<N_CLIENTPING[%i]: %i>", N_CLIENTPING, getint(p));
                    break;
                case N_TAKEFLAG:
                    printf("<N_TAKEFLAG[%i]: (flag:%i version:%i)>", N_TAKEFLAG, getint(p), getint(p));
                    break;
                case N_FROMAI:
                    printf("<N_FROMAI[%i] %i>", N_FROMAI, sender = getint(p));
                    break;
                default:
                    printf("<unkown packet %i (raw:%i n:%i)>", type, rawtype, curmsg);
                    break;
            }
        }
        ucharbuf q = p_;
        while(q.remaining()) printf("%i|", getint(q));
        printf("\n");
    }

    // Account login + character registration (protocol 280,
    // Dec 12): online-only. Server-side handlers shared by the
    // pre-N_CONNECT branch (login + character select, before the
    // player enters the world) and the connected branch (in-game
    // Switch Character re-listing, logout). The NAME is the
    // unique key (characters.name PRIMARY KEY); the account
    // scopes "my characters" (owner "acct:<username>", 3 max).
    // One character online per name: a second session may not
    // enter with a name that is already online (bots excluded —
    // their pool names are not player names; the select screen
    // never lists bot rows).
    static bool rpg_name_online(const char *name, int except_cn)
    {
        if(!name || !name[0]) return false;
        loopv(clients)
        {
            clientinfo *o = clients[i];
            if(!o || o->clientnum == except_cn) continue;
            if(o->state.ai.type != ai::AI_TYPE_NONE) continue;
            if(!strcmp(o->name, name)) return true;
        }
        return false;
    }
    // Character owner string for this connection's account.
    // Returns false when not logged in.
    static bool rpg_account_owner(clientinfo *ci, char *buf, int max)
    {
        if(!ci || !ci->account[0]) { if(buf && max > 0) buf[0] = '\0'; return false; }
        snprintf(buf, max, "acct:%.24s", ci->account);
        return true;
    }
    static bool rpg_valid_clientid(const char *text)
    {
        if(!text || !text[0] || strlen(text) > 40) return false;
        for(const char *c = text; *c; c++)
        {
            char ch = *c;
            if(!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '-' || ch == '_')) return false;
        }
        return true;
    }
    // Login rate limit (protocol 280): 10 attempts/minute per
    // connection, 30/minute per IP. Simple fixed windows; a
    // refused attempt still counts, so hammering stays refused.
    static bool rpg_login_ratelimited(clientinfo *ci)
    {
        if(totalmillis - ci->loginwindow > 60000) { ci->loginwindow = totalmillis; ci->loginattempts = 0; }
        ci->loginattempts++;
        bool limited = ci->loginattempts > 10;
        uint ip = getclientip(ci->clientnum);
        if(ip)
        {
            static std::map<uint, std::pair<int, int> > byip; // ip -> (window start, attempts)
            std::pair<int, int> &e = byip[ip];
            if(totalmillis - e.first > 60000) { e.first = totalmillis; e.second = 0; }
            e.second++;
            if(e.second > 30) limited = true;
            if(byip.size() > 4096) byip.clear(); // bound memory; windows restart
        }
        return limited;
    }
    // N_RPG_LOGIN handler (protocol 280). Modes: 0 login, 1
    // create, 2 token login, 3 reset, 4 logout (token revoke).
    // Never logs secret/token/reset code.
    static void rpg_handle_login(clientinfo *ci, int mode, const char *username, const char *secret, const char *extra, const char *clientid)
    {
        if(!ci) return;
        ci->connectmillis = totalmillis; // menu activity refreshes the 60s pre-N_CONNECT window
        if(rpg_valid_clientid(clientid)) copystring(ci->clientid, clientid);
        if(mode == 4) // logout: revoke the token, ack with LOGINOK + empty token
        {
            if(!ci->account[0]) { sendf(ci->clientnum, 1, "ris", N_RPG_LOGINFAIL, "notloggedin"); return; }
            string user; copystring(user, ci->account);
            rpg::account_logout(user);
            ci->account[0] = '\0';
            conoutf("rpg: account '%s' logged out (token revoked)", user);
            sendf(ci->clientnum, 1, "risss", N_RPG_LOGINOK, user, "", "");
            return;
        }
        if(ci->connectionState == CONNECTION_STATE_CONNECTED || ci->account[0])
        {
            sendf(ci->clientnum, 1, "ris", N_RPG_LOGINFAIL, "alreadyconnected");
            return;
        }
        if(rpg_login_ratelimited(ci))
        {
            conoutf("rpg: account login rate limited (client %d)", ci->clientnum);
            sendf(ci->clientnum, 1, "ris", N_RPG_LOGINFAIL, "ratelimited");
            return;
        }
        if(!rpg::connected())
        {
            sendf(ci->clientnum, 1, "ris", N_RPG_LOGINFAIL, "servererror");
            return;
        }
        char outuser[32], outtoken[128], outreset[32], reason[32];
        int ok = rpg::account_login(mode, username, secret, extra,
                                     outuser, sizeof(outuser), outtoken, sizeof(outtoken),
                                     outreset, sizeof(outreset), reason, sizeof(reason));
        if(!ok)
        {
            conoutf("rpg: account login refused (mode %d, %s)", mode, reason);
            sendf(ci->clientnum, 1, "ris", N_RPG_LOGINFAIL, reason);
            return;
        }
        copystring(ci->account, outuser);
        ci->loginattempts = 0; // a success clears the connection window
        // Drop fix (Dec 12): one live session per account. A reconnect
        // (auto-reconnect after a UDP stall, or a second launch) used to
        // leave the ghost session in the world holding the character;
        // it then timed out seconds later and saved over the new
        // session. The newest login supersedes older ones immediately.
        {
            int stale[16]; int nstale = 0;
            loopv(clients) { clientinfo *o = clients[i]; if(o && o != ci && o->account[0] && !strcmp(o->account, ci->account) && nstale < 16) stale[nstale++] = o->clientnum; }
            loopv(connects) { clientinfo *o = connects[i]; if(o && o != ci && o->account[0] && !strcmp(o->account, ci->account) && nstale < 16) stale[nstale++] = o->clientnum; }
            loopi(nstale)
            {
                conoutf("rpg: account '%s' duplicate session client %d superseded by client %d", ci->account, stale[i], ci->clientnum);
                disconnect_client(stale[i], DISC_KICK);
            }
        }
        // Pre-account characters owned by this install's client id
        // move into the account (cap 3, never anyone else's rows).
        if(ci->clientid[0])
        {
            defformatstring(owner)("acct:%s", ci->account);
            rpg::account_transfer_clientid(ci->clientid, owner);
        }
        conoutf("rpg: account '%s' logged in (mode %d)", ci->account, mode);
        sendf(ci->clientnum, 1, "risss", N_RPG_LOGINOK, outuser, outtoken, outreset);
    }
    // One list payload entry per row: "name|level|arch|model", entries
    // \x1f-separated (same precedent as N_RPG_RECIPES).
    static void rpg_handle_charlist(clientinfo *ci, const char *clientid, const char *localnames)
    {
        if(!ci) return;
        ci->connectmillis = totalmillis;
        char owner[64];
        if(!rpg_account_owner(ci, owner, sizeof(owner)))
        {
            // Online-only (protocol 280): no character list until logged in.
            sendf(ci->clientnum, 1, "ris", N_RPG_LOGINFAIL, "notloggedin");
            sendf(ci->clientnum, 1, "ris", N_RPG_CHARLISTRES, "");
            return;
        }
        if(rpg_valid_clientid(clientid)) copystring(ci->clientid, clientid);
        // Transfer again here: the client id may have arrived (via
        // HELLO/CHARLIST) after the login that first tried.
        if(ci->clientid[0]) rpg::account_transfer_clientid(ci->clientid, owner);
        clientid = owner; // import/claim/list all scope to the account
        char names[3][64]; int levels[3]; char archs[3][32]; char models[3][64];
        loopi(3) { names[i][0] = '\0'; levels[i] = 0; archs[i][0] = '\0'; models[i][0] = '\0'; }
        // Split localnames (\x1f-separated) for legacy claim/import.
        const char *ln[3]; int nln = 0;
        char localbuf[1024];
        if(localnames && localnames[0])
        {
            copystring(localbuf, localnames, sizeof(localbuf));
            char *s = localbuf;
            while(*s && nln < 3)
            {
                char *sep = strchr(s, '\x1f');
                if(sep) *sep = '\0';
                ln[nln++] = s;
                if(!sep) break;
                s = sep+1;
            }
        }
        // Behind-scenes local import (Dec 12): detailed entries
        // name|level|xp|copper|embers|arch|model|hotbar register
        // local-only characters; name-only legacy entries claim.
        if(rpg::connected()) loopi(nln)
        {
            char entry[512]; copystring(entry, ln[i], sizeof(entry));
            char *f[7]; char *cur = entry; bool detailed = true;
            loopj(7) { f[j] = strchr(cur, '|'); if(!f[j]) { detailed = false; break; } *f[j] = '\0'; cur = f[j]+1; }
            if(detailed)
            {
                // Validate model/hotbar character sets before storing.
                bool valid = strlen(entry) <= 32 && strlen(f[5]+1) < 64 && strlen(cur) < 128;
                for(const char *m = f[5]+1; valid && *m; m++) if(!((*m>='a'&&*m<='z')||(*m>='A'&&*m<='Z')||(*m>='0'&&*m<='9')||*m=='_'||*m=='-'||*m=='/')) valid = false;
                for(const char *h = cur; valid && *h; h++) if(!((*h>='0'&&*h<='9')||*h==','||*h=='-')) valid = false;
                if(valid) rpg::charimport_owner(entry, atoi(f[0]+1), atoi(f[1]+1), atoi(f[2]+1), atoi(f[3]+1), f[4]+1, f[5]+1, cur, clientid);
                ln[i] = entry; // claimed/imported already; harmless re-claim below uses plain name
                // ln points into entry which dies each iteration, so
                // copy name back into localbuf segment is unnecessary:
                // charlist_owner claim is idempotent and import done.
                // Prevent dangling pointer use by clearing slot.
                ln[i] = "";
            }
        }
        int n = 0;
        if(rpg::connected()) n = rpg::charlist_owner(clientid, ln, nln, names, levels, archs, models, 3);
        char payload[2048]; payload[0] = '\0';
        loopi(n)
        {
            if(i) concatstring(payload, "\x1f");
            defformatstring(entry)("%s|%d|%s|%s", names[i], levels[i], archs[i], models[i]);
            concatstring(payload, entry);
        }
        conoutf("rpg: charlist -> %d character(s)", n);
        sendf(ci->clientnum, 1, "ris", N_RPG_CHARLISTRES, payload);
    }
    static void rpg_handle_charcreate(clientinfo *ci, const char *name, const char *arch, const char *model, const char *clientid)
    {
        if(!ci) return;
        ci->connectmillis = totalmillis;
        char owner[64];
        if(!rpg_account_owner(ci, owner, sizeof(owner)))
        {
            sendf(ci->clientnum, 1, "ris", N_RPG_LOGINFAIL, "notloggedin");
            sendf(ci->clientnum, 1, "riis", N_RPG_CHARCREATERES, 0, "not logged in");
            return;
        }
        (void)clientid; // ownership is the account, never the supplied id
        int reason = 1;
        int ok = 0;
        if(rpg::connected()) ok = rpg::charcreate_owner(name, arch, model, owner, reason) ? 1 : 0;
        const char *rtext = "";
        if(!ok) rtext = reason == 2 ? "slots full" : "not available";
        sendf(ci->clientnum, 1, "riis", N_RPG_CHARCREATERES, ok, rtext);
        if(ok) conoutf("rpg: character '%s' registered", name);
        else conoutf("rpg: character create refused '%s' (%s)", name, rtext);
    }
    static void rpg_handle_chardelete(clientinfo *ci, const char *name, const char *clientid)
    {
        if(!ci) return;
        ci->connectmillis = totalmillis;
        char owner[64];
        if(!rpg_account_owner(ci, owner, sizeof(owner)))
        {
            sendf(ci->clientnum, 1, "ris", N_RPG_LOGINFAIL, "notloggedin");
            sendf(ci->clientnum, 1, "ri2", N_RPG_CHARDELETERES, 0);
            return;
        }
        (void)clientid;
        int ok = 0;
        if(rpg::connected()) ok = rpg::chardelete_owner(name, owner) ? 1 : 0;
        sendf(ci->clientnum, 1, "ri2", N_RPG_CHARDELETERES, ok);
    }

    void parsepacket(int sender, int chan, packetbuf &p)     // has to parse exactly each byte of the packet
    {
        if(dbgnetwork) dumpReceivedPackage(sender, chan, p);
        if(sender<0 || p.packet->flags&ENET_PACKET_FLAG_UNSEQUENCED || chan > 2) return;
        char text[MAXTRANS];
        int type;
        clientinfo *ci = sender>=0 ? getinfo(sender) : NULL, *cq = ci, *cm = ci;
        if(ci && ci->connectionState != CONNECTION_STATE_CONNECTED)
        {
            // Only allow client to send us a file while when it should
            if(chan != 1 && (chan != 2 || ci->connectionState != CONNECTION_STATE_SERVER_HELLO)) return;
            else
            {
                type = getint(p);

                switch(type)
                {
                    case N_CONNECT:
                    {
                        if(chan != 1) return;
                        getstring(text, p);
                        filtertext(text, text, NAMEALLOWSPACES, MAXNAMELEN);
                        if(!text[0]) copystring(text, "unnamed");
                        copystring(ci->name, text, MAXNAMELEN+1);

                        ci->state.playerclass = getint(p);
                        ci->state.playermodel = getint(p);

                        getstring(text, p);
                        int disc = allowconnect(ci, text);
                        if(disc)
                        {
                            //TODO: check if would be allowed to stay when having authenticated
                            disconnect_client(sender, disc);
                            return;
                        }
                        // Account login (protocol 280): entering
                        // requires a logged-in account. The named
                        // character must load under the account
                        // owner (owned, claimable legacy, or new),
                        // and must not already be online under
                        // another session. Bots never send N_CONNECT.
                        {
                            char owner[64];
                            if(!rpg_account_owner(ci, owner, sizeof(owner)))
                            {
                                sendf(sender, 1, "ris", N_RPG_LOGINFAIL, "notloggedin");
                                sendservmsgf(sender, "Log in to your account first.");
                                conoutf("rpg: client %d refused N_CONNECT: not logged in", sender);
                                disconnect_client(sender, DISC_KICK);
                                return;
                            }
                            if(ci->clientid[0]) rpg::account_transfer_clientid(ci->clientid, owner);
                            if(rpg::connected() && !rpg::char_canenter(owner, ci->name))
                            {
                                sendservmsgf(sender, "That character belongs to another player.");
                                conoutf("rpg: client %d refused N_CONNECT: '%s' belongs to another player", sender, ci->name);
                                disconnect_client(sender, DISC_KICK);
                                return;
                            }
                        }
                        if(rpg_name_online(ci->name, sender))
                        {
                            sendservmsgf(sender, "That character is already online.");
                            conoutf("rpg: client %d refused N_CONNECT: '%s' is already online", sender, ci->name);
                            disconnect_client(sender, DISC_KICK);
                            return;
                        }

                        // Only finish connection when we're not waiting for authentication
                        if(ci->connectionState == CONNECTION_STATE_NONE) finishConnect(ci);
                    }
                    break;

                    case N_RPG_HELLO: // register this install's client id, before N_CONNECT (no character list until logged in)
                    {
                        if(chan != 1) return;
                        getstring(text, p);
                        // Opaque install id (32 hex chars, or the tmp-
                        // session form): alphanumerics + '-'/'_' only,
                        // max 40 chars; anything else is ignored. It
                        // only names pre-account rows for transfer
                        // into the account on login.
                        if(rpg_valid_clientid(text)) copystring(ci->clientid, text);
                        ci->connectmillis = totalmillis; // menu activity refreshes the 60s pre-N_CONNECT window
                    }
                    break;

                    case N_RPG_LOGIN: // account login/create/token/reset/logout (protocol 280), before N_CONNECT
                    {
                        if(chan != 1) return;
                        int mode = getint(p);
                        char user[64]; user[0] = '\0'; getstring(user, p);
                        string secret; getstring(secret, p);
                        string extra; getstring(extra, p);
                        char cid[64]; cid[0] = '\0'; getstring(cid, p);
                        rpg_handle_login(ci, mode, user, secret, extra, cid);
                    }
                    break;

                    case N_RPG_CHARLIST: // my account's characters, before N_CONNECT (login required)
                    {
                        if(chan != 1) return;
                        char cid[64]; cid[0] = '\0';
                        getstring(cid, p);
                        string localnames; getstring(localnames, p);
                        ci->connectmillis = totalmillis; // PLAY click refreshes the 45s pre-N_CONNECT window
                        rpg_handle_charlist(ci, cid, localnames);
                    }
                    break;

                    case N_RPG_CHARCREATE: // create + register a character, before N_CONNECT (login required)
                    {
                        if(chan != 1) return;
                        char cname[64]; cname[0] = '\0';
                        getstring(cname, p);
                        char arch[32]; arch[0] = '\0';
                        getstring(arch, p);
                        char model[64]; model[0] = '\0';
                        getstring(model, p);
                        char cid[64]; cid[0] = '\0';
                        getstring(cid, p);
                        filtertext(cname, cname, NAMEALLOWSPACES, MAXNAMELEN);
                        if(!cname[0]) { sendf(sender, 1, "riis", N_RPG_CHARCREATERES, 0, "not available"); break; }
                        rpg_handle_charcreate(ci, cname, arch, model, cid);
                    }
                    break;

                    case N_RPG_CHARDELETE: // delete my character, before N_CONNECT (login required)
                    {
                        if(chan != 1) return;
                        char cname[64]; cname[0] = '\0';
                        getstring(cname, p);
                        char cid[64]; cid[0] = '\0';
                        getstring(cid, p);
                        filtertext(cname, cname, NAMEALLOWSPACES, MAXNAMELEN);
                        if(!cname[0]) { sendf(sender, 1, "ri2", N_RPG_CHARDELETERES, 0); break; }
                        rpg_handle_chardelete(ci, cname, cid);
                    }
                    break;

                    // (N_RPG_SALTREQ / N_RPG_RECOVERYACK /
                    // N_RPG_RESETREQ stay removed — no cases: an old
                    // client is refused at N_SERVINFO by the
                    // protocol version check, so they cannot arrive.)
                    case N_CLIENT_AUTH:
                        if(ci->connectionState != CONNECTION_STATE_SERVER_HELLO) return;
                        if(chan == 1)
                        {
                            // Client does not have a cert, we don't allow that in vanilla
                            sendservmsgf(sender, "This servers requires you to be authenticated to play.");
                            conoutf("%i failed to authenticate (no cert).", sender);
                            disconnect_client(sender, DISC_KICK);
                        }
                        else
                        {
                            conoutf("Receiving client certificate and challenge from %s.", colorname(ci));

                            int encryptedRandomnessLength = getint(p);
                            ucharbuf encryptedRandomness = p.subbuf(encryptedRandomnessLength);

                            defformatstring(clientCertFileName)("resources/cert/current-client-%i.pub", ci->clientnum);
                            ci->clientCertificate = opentempfile(clientCertFileName, "w+b");

                            if(!ci->clientCertificate)
                            {
                                sendservmsgf(sender, "Could not open client cert file on the server.");
                                conoutf("Could not open cert file for %s.", colorname(ci));
                                disconnect_client(sender, DISC_KICK);
                            }
                            else
                            {
                                ci->clientCertificate->seek(0, SEEK_SET);
                                ci->clientCertificate->write(p.buf+p.len, p.remaining());
                                ci->clientCertificate->seek(0, SEEK_SET);

                                if(!auth::verifyCertificateWithCA(ci->clientCertificate))
                                {
                                    sendservmsgf(sender, "Failed to verify certificate with CA.");
                                    conoutf("%s's certificate could not be verified with CA.", colorname(ci));
                                    disconnect_client(sender, DISC_KICK);
                                }
                                else if(!auth::verifyNotInCRL(ci->clientCertificate))
                                {
                                    sendservmsgf(sender, "Your certificate was found in the CRL.");
                                    conoutf("Client certificate is in the CRL %s.", colorname(ci));
                                    disconnect_client(sender, DISC_KICK);
                                }
                                else
                                {
                                    uchar *out = NULL; int outSize = 0;
                                    if(!auth::decryptWithPrivateCert(auth::serverCertificatePrivate, encryptedRandomness.buf, encryptedRandomness.maxlen, &out, &outSize))
                                    {
                                        sendservmsgf(sender, "Failed to decrypt the random data.");
                                        conoutf("Failed to decrypt the random client data of %s.", colorname(ci));
                                        disconnect_client(sender, DISC_KICK);
                                    }
                                    else
                                    {
                                        uchar *challengeOut = NULL; int challengeOutSize = 0;

                                        auth::getRandom(&ci->authrandom);

                                        if(!auth::encryptWithPublicCert(ci->clientCertificate, ci->authrandom, sizeof(string), &challengeOut, &challengeOutSize))
                                        {
                                            sendservmsgf(sender, "Failed to generate challenge.");
                                            conoutf("Failed to generate challenge for %s.", colorname(ci));
                                            disconnect_client(sender, DISC_KICK);
                                        }
                                        else
                                        {
                                            // Return the favour
                                            // NOTE: we use channel 2 here too, even though we're not sending files
                                            ci->connectionState = CONNECTION_STATE_CLIENT_AUTH;
                                            sendf(sender, 2, "rim+m+", N_SERVER_AUTH, outSize, out, challengeOutSize, challengeOut);
                                            delete [] challengeOut;
                                            delete [] out;
                                        }
                                    }
                                }
                            }
                        }
                    break;

                    case N_AUTH_FINISH:
                    {
                        if(chan != 1 && ci->connectionState != CONNECTION_STATE_CLIENT_AUTH) return;

                        //Verify the challenge result
                        int challengeResultLength = getint(p);
                        ucharbuf challengeResult = p.subbuf(challengeResultLength);
                        bool passed = false;

                        if(challengeResultLength == sizeof(ci->authrandom))
                        {
                            passed = true;
                            for(int i = 0; i < sizeof(ci->authrandom); i++)
                            {
                                if(challengeResult.buf[i] != ci->authrandom[i])
                                {
                                    passed = false;
                                    break;
                                }
                            }
                        }

                        if(!passed)
                        {
                            sendservmsgf(sender, "Failed to verify challenge.");
                            conoutf("%s failed it's challenge. %c (%i = %i) -> %c (%lu)\n", colorname(ci), challengeResult.buf[0], challengeResult.maxlen, challengeResultLength, ci->authrandom[0], sizeof(ci->authrandom));
                            disconnect_client(sender, DISC_KICK);
                        }
                        else
                        {
                            sendservmsgf(sender, "successfully authenticated");
                            conoutf("%s successfully autenticated", colorname(ci));
                            //Finish connecting, client successfully authenticated
                            finishConnect(ci);
                        }
                    }
                    break;

                    case N_PING:
                        sendf(sender, 1, "i2", N_PONG, getint(p));
                        break;

                    case N_CLIENTPING:
                        ci->ping = getint(p);
                        break;

                    default:
                        printf("Ignoring client packet awaiting authentication %s(%i): %i (%i).\n", ci->name, ci->clientnum, type, ci->connectionState);
                        //disconnect_client(sender, DISC_MSGERR);
                    break;
                }
                return;
            }
        }
        else if(chan==2)
        {
            receivefile(sender, p.buf, p.maxlen);
            return;
        }

        if(p.packet->flags&ENET_PACKET_FLAG_RELIABLE) reliablemessages = true;
        #define QUEUE_AI clientinfo *cm = cq;
        #define QUEUE_MSG { if(cm && (!cm->local || demorecord || hasnonlocalclients())) while(curmsg<p.length()) cm->messages.add(p.buf[curmsg++]); }
        #define QUEUE_BUF(body) { \
            if(cm && (!cm->local || demorecord || hasnonlocalclients())) \
            { \
                curmsg = p.length(); \
                { body; } \
            } \
        }

        #define QUEUE_INT(n) QUEUE_BUF(putint(cm->messages, n))
        #define QUEUE_UINT(n) QUEUE_BUF(putuint(cm->messages, n))
        #define QUEUE_STR(text) QUEUE_BUF(sendstring(text, cm->messages))
        #ifdef SERVER
            #define CHECK_EDITMUTE  \
                if(lua::pushEvent("client.isMuted")) \
                { \
                    lua_pushnumber(lua::L, ci->clientnum); \
                    lua_pushnumber(lua::L, 1); \
                    lua_call(lua::L, 2, 1); \
                        int res = lua_tonumber(lua::L, -1); \
                    lua_pop(lua::L, 1); \
                    if (res == 1) break; /* Is muted */ \
                }
        #else
            #define CHECK_EDITMUTE 
        #endif
        int curmsg;
        while((curmsg = p.length()) < p.maxlen) switch(type = checktype(getint(p), ci))
        {
            case N_POS:
            {
                int pcn = getuint(p);
                int physstate = p.get() & 7; // 3 bits phys state (rest: lifesequence/move/strafe); fall tracking reads it
                uint flags = getuint(p);
                clientinfo *cp = getinfo(pcn);
                if(cp && pcn != sender && cp->ownernum != sender) cp = NULL;
                vec pos;
                loopk(3)
                {
                    int n = p.get(); n |= p.get()<<8; if(flags&(1<<k)) { n |= p.get()<<16; if(n&0x800000) n |= -1<<24; }
                    pos[k] = n/DMF;
                }
                loopk(3) p.get();
                int mag = p.get(); if(flags&(1<<3)) mag |= p.get()<<8;
                int dir = p.get(); dir |= p.get()<<8;
                vec vel = vec((dir%360)*RAD, (clamp(dir/360, 0, 180)-90)*RAD).mul(mag/DVELF);
                if(flags&(1<<4))
                {
                    p.get(); if(flags&(1<<5)) p.get();
                    if(flags&(1<<6)) loopk(2) p.get();
                }
                if(cp)
                {
                    if((!ci->local || demorecord || hasnonlocalclients()) && (cp->state.state==CS_ALIVE || cp->state.state==CS_EDITING))
                    {
                        // 220 used to be 180 but that caused a TAG_TYPE disconnect for classes with higher speeds
                        //todo: raise (or lower) the bar as more classes are added
                        float dvel = max(vel.magnitude2(), (float)fabs(vel.z));
                        if(!ci->local && !m_edit && ((!m_classes && dvel >= 180) || dvel >= 220))
                            cp->setexceeded();
                        cp->position.setsize(0);
                        while(curmsg<p.length()) cp->position.add(p.buf[curmsg++]);
                    }
                    if(smode && cp->state.state==CS_ALIVE) smode->moved(cp, cp->state.o, cp->gameclip, pos, (flags&0x80)!=0);
                    // --- RPG: Shattered Shield ability layer (milestone step 3, additive; see src/rpg) ---
                    // Test-pinned monsters keep their server-set position; client N_POS is ignored.
                    // Only the rpgspawnmonster debug command sets the pin. Real gameplay is untouched.
                    if(!rpg::ispinmonster(cp->clientnum)) cp->state.o = pos;
                    cp->gameclip = (flags&0x80)!=0;
                    rpg_env_postrack(cp, pos, physstate); // fall damage (Dec 26): peak/landing from the position stream

                    if(!cp->maploaded && cp->state.ai.type == ai::AI_TYPE_NONE)
                    {
                        cp->maploaded = totalmillis;
                    }
                }
                break;
            }

            case N_TELEPORT:
            {
                int pcn = getint(p), teleport = getint(p), teledest = getint(p);
                clientinfo *cp = getinfo(pcn);
                if(cp && pcn != sender && cp->ownernum != sender) cp = NULL;
                if(cp && (!ci->local || demorecord || hasnonlocalclients()) && (cp->state.state==CS_ALIVE || cp->state.state==CS_EDITING))
                {
                    flushclientposition(*cp);
                    sendfnear(cp->state.o, RPG_NEAR_RADIUS, 0, cp->ownernum, "ri4x", N_TELEPORT, pcn, teleport, teledest, cp->ownernum);
                }
                break;
            }

            case N_JUMPPAD:
            {
                int pcn = getint(p), jumppad = getint(p);
                clientinfo *cp = getinfo(pcn);
                if(cp && pcn != sender && cp->ownernum != sender) cp = NULL;
                if(cp && (!ci->local || demorecord || hasnonlocalclients()) && (cp->state.state==CS_ALIVE || cp->state.state==CS_EDITING))
                {
                    cp->setpushed();
                    flushclientposition(*cp);
                    sendfnear(cp->state.o, RPG_NEAR_RADIUS, 0, cp->ownernum, "ri3x", N_JUMPPAD, pcn, jumppad, cp->ownernum);
                }
                break;
            }

            case N_FROMAI:
            {
                int qcn = getint(p);
                if(qcn < 0) cq = ci;
                else
                {
                    cq = getinfo(qcn);
                    if(cq && qcn != sender && cq->ownernum != sender) cq = NULL;
                }
                break;
            }

            case N_EDITMODE:
            {
                int val = getint(p);
                if(!ci->local && !m_edit) break;
                if(val ? ci->state.state!=CS_ALIVE && ci->state.state!=CS_DEAD : ci->state.state!=CS_EDITING) break;
                if(smode)
                {
                    if(val) smode->leavegame(ci);
                    else smode->entergame(ci);
                }
                if(val)
                {
                    ci->state.editstate = ci->state.state;
                    ci->state.state = CS_EDITING;
                    ci->events.setsize(0);
                    ci->state.rockets.reset();
                    ci->state.grenades.reset();
                }
                else ci->state.state = ci->state.editstate;
                QUEUE_MSG;
                break;
            }

            case N_MAPCRC:
            {
                getstring(text, p);
                int crc = getint(p);
                if(!ci) break;
                if(strcmp(text, smapname))
                {
                    if(ci->clientmap[0])
                    {
                        ci->clientmap[0] = '\0';
                        ci->mapcrc = 0;
                    }
                    else if(ci->mapcrc > 0) ci->mapcrc = 0;
                    break;
                }
                copystring(ci->clientmap, text);
                ci->mapcrc = text[0] ? crc : 1;
                checkmaps();
                if(cq && cq != ci && cq->ownernum != ci->clientnum) cq = NULL;
                break;
            }

            case N_CHECKMAPS:
                checkmaps(sender);
                break;

            case N_BG_MAPSYNC: // BG map auto-sync (protocol 289): subtype 0 = client bundle hash report
            {
                int subtype = getint(p);
                if(subtype != 0 || chan != 1) return; // subtype 1 is server->client only
                getstring(text, p);
                uint clienthash = uint(getint(p));
                if(ci) bgmapsync_check(ci, text, clienthash);
                break;
            }

            case N_TRYSPAWN:
            {
                int pc = getint(p),
                    pm = getint(p);
                if(!ci || !cq || cq->state.state!=CS_DEAD || cq->state.lastspawn>=0 || (smode && !smode->canspawn(cq))) break;
                // BG map auto-sync spawn hold: while the client's map
                // bundle hash is unknown or a push is outstanding,
                // spawning waits (timeout fallback in bgmapsync_tick
                // releases with a player message, never forever).
                if(cq == ci && bgmapsync_syncing(ci))
                {
                    if(totalmillis - ci->bgsyncholdmsg >= 5000)
                    {
                        ci->bgsyncholdmsg = totalmillis;
                        sendf(ci->clientnum, 1, "ris", N_SERVMSG,
                              "Updating battleground map from server, spawning when it matches...");
                    }
                    break;
                }
                // KOTH 5s respawn is server-authoritative (Ed, Dec 25):
                // an early spawn request (modified client, raced click)
                // waits out deadflush instead of flushing past death.
                if(m_koth && cq->state.deadflush && gamemillis < cq->state.deadflush) break;
                if(!ci->clientmap[0] && !ci->mapcrc)
                {
                    ci->mapcrc = -1;
                    checkmaps();
                    if(ci == cq) { if(ci->state.state != CS_DEAD) break; }
                    else if(cq->ownernum != ci->clientnum) { cq = NULL; break; }
                }
                cq->state.playerclass = pc;
                cq->state.playermodel = pm;
                conoutf("rpg: N_TRYSPAWN from '%s': client sent pm=%d, server now playermodel=%d", cq->name, pm, cq->state.playermodel);
                if(cq->state.deadflush)
                {
                    flushevents(cq, cq->state.deadflush);
                    cq->state.respawn();
                }
                cleartimedevents(cq);
                if (smode) smode->onSpawn(cq);
                sendspawn(cq);
                break;
            }

            case N_GUNSELECT:
            {
                int gunselect = getint(p);
                if(!cq || cq->state.state!=CS_ALIVE) break;
                cq->state.gunselect = WEAP_CLAMP(gunselect);
                QUEUE_AI;
                QUEUE_MSG;
                break;
            }

            case N_SPAWN:
            {
                int ls = getint(p), gunselect = getint(p);
                if(!cq || (cq->state.state!=CS_ALIVE && cq->state.state!=CS_DEAD) || ls!=cq->state.lifesequence || cq->state.lastspawn<0) break;
                cq->state.lastspawn = -1;
                cq->state.state = CS_ALIVE;
                cq->state.gunselect = WEAP_CLAMP(gunselect);
                cq->exceeded = 0;
                if(smode) smode->spawned(cq);
                QUEUE_AI;
                QUEUE_BUF({
                    putint(cm->messages, N_SPAWN);
                    sendstate(cq->state, cm->messages);
                });
                break;
            }

            case N_SUICIDE:
            {
                if(cq) cq->addevent(new suicideevent(getint(p)));
                break;
            }

            // --- RPG: Shattered Shield ability layer (milestone step 3, additive; see src/rpg) ---
            case N_RPG_CAST:
            {
                int ability = getint(p), yaw = getint(p), advisory = getint(p);
                if(cq) rpg_cast(cq, ability, yaw, advisory);
                break;
            }
            // --- RPG: Magi AoE (Nov 29, additive) ---
            // Ground-targeted AoE cast: the client sends the ability id +
            // the ground point (x, y, z as DMF ints). rpg_castground
            // validates, clamps, checks LOS, then runs the shared gate.
            case N_RPG_CASTGROUND:
            {
                // Read the point sequentially: vec(...) with three
                // getint(p) arguments has unspecified evaluation order,
                // and g++ evaluates right-to-left, swapping x and z
                // (the Nov 29 headless test showed the monster's x in
                // the server's z). Separate statements are sequenced.
                int ability = getint(p);
                float px = float(getint(p))/DMF;
                float py = float(getint(p))/DMF;
                float pz = float(getint(p))/DMF;
                vec pos(px, py, pz);
                if(cq) rpg_castground(cq, ability, pos);
                break;
            }
            // --- RPG: Shattered Shield quest chain v1 (additive; see src/rpg) ---
            case N_RPG_TALK:
            {
                int npcidx = getint(p);
                if(cq) rpg_talk(cq, npcidx);
                break;
            }
            case N_RPG_CHAT: // Chat Phase B: typed send (type, target, text)
            {
                int chattype = getint(p);
                string target, text;
                getstring(target, p);
                getstring(text, p);
                filtertext(text, text);
                if(!cq || !text[0]) break;
                if(!rpg_chatfloodgate(cq)) break;
                switch(chattype)
                {
                    case CHAT_MSG_SAY:
                        // Slash lines keep the command dispatcher (the
                        // client parser owns /w /g /r; the rest land here).
                        if(text[0] == '/' && rpg::mapactive(smapname)) rpg_chatcmd(cq, text);
                        else rpg_worldsay(cq, text);
                        break;
                    case CHAT_MSG_GUILD:
                        if(!rpg_clansay(cq, text)) rpg_qmsg(cq, "You are not in a clan. (/clancreate <name> <tag>)");
                        break;
                    case CHAT_MSG_PARTY:
                        if(!rpg_partysaychat(cq, text)) rpg_qmsg(cq, "You are not in a party. (/pinvite <name> to start one)");
                        break;
                    case CHAT_MSG_WHISPER:
                    case CHAT_MSG_WHISPER_INFORM:
                        rpg_whisper(cq, target, text);
                        break;
                    default: // SYSTEM is read-only; unknown types refused
                        rpg_qmsg(cq, "The System tab is read-only. Switch to World, Clan, Party or Whisper to chat.");
                        break;
                }
                break;
            }
            case N_RPG_GM: // GM support ticket (kind, ticket, text)
            {
                int kind = getint(p), ticket = getint(p);
                string text; getstring(text, p); filtertext(text, text);
                if(cq && text[0] && rpg_chatfloodgate(cq)) rpg_gm_ticket(cq, kind, ticket, text);
                break;
            }
            case N_RPG_WHISPER: // legacy whisper send (target, text); delivery is typed
            {
                string target, text;
                getstring(target, p);
                getstring(text, p);
                filtertext(text, text);
                if(cq && rpg_chatfloodgate(cq)) rpg_whisper(cq, target, text);
                break;
            }
            case N_RPG_CLANSAY: // legacy clan send (text); delivery is typed
            {
                getstring(text, p);
                filtertext(text, text);
                if(cq && rpg_chatfloodgate(cq) && !rpg_clansay(cq, text)) rpg_qmsg(cq, "You are not in a clan. (/clancreate <name> <tag>)");
                break;
            }
            case N_RPG_SOCREQ: // social window v1 (.148): data request (kind, arg)
            {
                int kind = getint(p);
                string arg;
                getstring(arg, p);
                filtertext(arg, arg);
                if(cq) rpg_social_sync(cq, kind, arg);
                break;
            }
            // Account login (protocol 280): in-world only logout
            // (mode 4) is accepted; the handler refuses the rest.
            // Same character handlers as the pre-N_CONNECT branch —
            // in-game Switch Character re-lists from here.
            case N_RPG_LOGIN:
            {
                int mode = getint(p);
                char user[64]; user[0] = '\0'; getstring(user, p);
                string secret; getstring(secret, p);
                string extra; getstring(extra, p);
                char cid[64]; cid[0] = '\0'; getstring(cid, p);
                if(cq) rpg_handle_login(cq, mode, user, secret, extra, cid);
                break;
            }
            case N_RPG_CHARLIST:
            {
                char cid[64]; cid[0] = '\0';
                getstring(cid, p);
                string localnames; getstring(localnames, p);
                if(cq) rpg_handle_charlist(cq, cid, localnames);
                break;
            }
            case N_RPG_CHARCREATE:
            {
                char cname[64]; cname[0] = '\0';
                getstring(cname, p);
                char arch[32]; arch[0] = '\0';
                getstring(arch, p);
                char model[64]; model[0] = '\0';
                getstring(model, p);
                char cid[64]; cid[0] = '\0';
                getstring(cid, p);
                filtertext(cname, cname, NAMEALLOWSPACES, MAXNAMELEN);
                if(!cname[0]) { if(cq) sendf(cq->clientnum, 1, "riis", N_RPG_CHARCREATERES, 0, "not available"); break; }
                if(cq) rpg_handle_charcreate(cq, cname, arch, model, cid);
                break;
            }
            case N_RPG_CHARDELETE:
            {
                char cname[64]; cname[0] = '\0';
                getstring(cname, p);
                char cid[64]; cid[0] = '\0';
                getstring(cid, p);
                filtertext(cname, cname, NAMEALLOWSPACES, MAXNAMELEN);
                if(!cname[0]) { if(cq) sendf(cq->clientnum, 1, "ri2", N_RPG_CHARDELETERES, 0); break; }
                if(cq) rpg_handle_chardelete(cq, cname, cid);
                break;
            }
            case N_RPG_RESPOND: // quest engine v2: dialogue response button
            {
                int idx = getint(p);
                if(cq) rpg_respond(cq, idx);
                break;
            }
            case N_RPG_QABANDON: // abandon quest (Dec 11, protocol 279)
            {
                int qid = getint(p);
                if(cq) rpg_questabandon(cq, qid);
                break;
            }
            case N_RPG_QSHARE: // quest sharing (Dec 29 audit, protocol 291)
            {
                int action = getint(p);
                int qid = getint(p);
                if(cq) rpg_questshare(cq, action, qid);
                break;
            }
            case N_BG_CANCEL: // battlegrounds v0.1.41: leave the queue
            {
                if(cq) bg_queue_cancel(cq);
                break;
            }
            case N_BG_LEAVE: // battlegrounds BG cluster, Nov 3: leave the match (per-player)
            {
                if(cq) bg_leave(cq);
                break;
            }
            // --- RPG: Shattered Shield inventory (milestone step 4, additive; see src/rpg) ---
            case N_RPG_EQUIP:
            {
                string itemid; getstring(itemid, p);
                if(cq) rpg_equip(cq, itemid);
                break;
            }
            case N_RPG_UNEQUIP:
            {
                int slot = getint(p);
                if(cq) rpg_unequip(cq, slot);
                break;
            }
            case N_RPG_USE:
            {
                string itemid; getstring(itemid, p);
                if(cq) rpg_use(cq, itemid);
                break;
            }
            case N_RPG_DROP:
            {
                string itemid; getstring(itemid, p);
                if(cq) rpg_dropitem(cq, itemid);
                break;
            }
            case N_RPG_INVL:
            {
                if(cq) rpg_syncinv(cq);
                break;
            }
            // Fixed slots (Dec 1): move one inventory slot (from, to slot indices).
            case N_RPG_INVMOVE:
            {
                int from = getint(p), to = getint(p);
                if(cq) rpg_invmove(cq, from, to);
                break;
            }
            // v0.1.23 VENDOR: buy/sell (server-authoritative, gold + inventory).
            case N_RPG_BUY:
            {
                string itemid; getstring(itemid, p);
                if(cq) rpg_buy(cq, itemid);
                break;
            }
            case N_RPG_SELL:
            {
                string itemid; getstring(itemid, p);
                if(cq) rpg_sell(cq, itemid);
                break;
            }
            // Crafting Phase 1 (server-authoritative, Oct 27).
            case N_RPG_CRAFT:
            {
                string itema, itemb; getstring(itema, p); getstring(itemb, p);
                if(cq) rpg_craft(cq, itema, itemb);
                break;
            }
            case N_RPG_CRAFTL:
            {
                if(cq) rpg_sendrecipes(cq);
                break;
            }
            // Gathering/mining (protocol 291, Dec 29): nodeid only; the
            // server validates range/tool/node state and owns the channel.
            case N_RPG_GATHER:
            {
                int nodeid = getint(p);
                if(cq) rpg_gather(cq, nodeid);
                break;
            }

            case N_SHOOT:
            {
                shotevent *shot = new shotevent;
                shot->id = getint(p);
                shot->millis = cq ? cq->geteventmillis(gamemillis, shot->id) : 0;
                shot->gun = getint(p);
                loopk(3) shot->from[k] = getint(p)/DMF;
                loopk(3) shot->to[k] = getint(p)/DMF;
                int hits = getint(p);
                loopk(hits)
                {
                    if(p.overread()) break;
                    hitinfo &hit = shot->hits.add();
                    hit.target = getint(p);
                    hit.lifesequence = getint(p);
                    hit.dist = getint(p)/DMF;
                    hit.rays = getint(p);
                    hit.headshot = getint(p);
                    loopk(3) hit.dir[k] = getint(p)/DNF;
                }
                shot->numrays = getint(p);
                loopj(shot->numrays)
                {
                    if(p.overread()) break;
                    ivec &ray = shot->rays.add();
                    loopk(3) ray[k] = getint(p);
                }
                if(cq)
                {
                    cq->addevent(shot);
                    cq->setpushed();
                }
                else delete shot;
                break;
            }

            case N_EXPLODE:
            {
                explodeevent *exp = new explodeevent;
                int cmillis = getint(p);
                exp->millis = cq ? cq->geteventmillis(gamemillis, cmillis) : 0;
                exp->gun = getint(p);
                exp->id = getint(p);
                exp->direct = getint(p);
                int hits = getint(p);
                loopk(hits)
                {
                    if(p.overread()) break;
                    hitinfo &hit = exp->hits.add();
                    hit.target = getint(p);
                    hit.lifesequence = getint(p);
                    hit.dist = getint(p)/DMF;
                    hit.rays = getint(p);
                    hit.headshot = getint(p);
                    loopk(3) hit.dir[k] = getint(p)/DNF;
                }
                if(cq) cq->addevent(exp);
                else delete exp;
                break;
            }

            case N_ITEMPICKUP:
            {
                int n = getint(p);
                if(!cq) break;
                pickupevent *pickup = new pickupevent;
                pickup->ent = n;
                cq->addevent(pickup);
                break;
            }

            case N_TEXT:
            {
                QUEUE_AI;
                getstring(text, p);
                filtertext(text, text);
                // RPG: '/' chat commands (party + safety v1). Handled here and
                // never broadcast. Non-RPG maps keep stock behavior below.
                if(rpg::mapactive(smapname))
                {
                    // Chat Phase B: server flood gate covers slash
                    // commands and World lines alike; delivery is the
                    // typed packet (sender copy included, no local echo).
                    if(!rpg_chatfloodgate(cq)) break;
                    if(text[0] == '/') { rpg_chatcmd(cq, text); break; }
                    rpg_worldsay(cq, text);
                    break;
                }
                QUEUE_MSG;
                QUEUE_STR(text);
                break;
            }

            case N_SAYTEAM:
            {
                getstring(text, p);
                // RPG: Clan tab repoints from teamsay to the real clan channel.
                // On RPG maps, a clan member's Clan-tab line goes to online clan
                // members only (with [TAG]); non-members keep stock team behavior.
                if(rpg::mapactive(smapname))
                {
                    // Chat Phase B: flood gate, then the shared clan
                    // fan-out (typed, sender copy included).
                    if(!rpg_chatfloodgate(cq)) break;
                    if(rpg_clansay(cq, text)) break;
                    // no clan: fall through to stock team chat
                }
                if(!ci || !cq || (ci->state.state==CS_SPECTATOR && !ci->local && ci->privilege < PRIV_MASTER) || !m_teammode || !cq->team[0]) break;
                loopv(clients)
                {
                    clientinfo *t = clients[i];
                    if(t==cq || t->state.state==CS_SPECTATOR || t->state.ai.type != ai::AI_TYPE_NONE || strcmp(cq->team, t->team)) continue;
                    if(rpg::mapactive(smapname) && rpg::ismuted(t->name, cq->name)) continue; // RPG mute applies to Clan too
                    sendf(t->clientnum, 1, "riis", N_SAYTEAM, cq->clientnum, text);
                }
                break;
            }

            case N_SWITCHNAME:
            {
                QUEUE_AI;
                QUEUE_MSG;
                getstring(text, p);
                filtertext(text, text, NAMEALLOWSPACES, MAXNAMELEN);
                if(!text[0]) copystring(text, "unnamed");
                // Account login (protocol 280): a switch may only
                // load a character that belongs to this account
                // (owned, claimable, or new), and must not take a
                // name that is already online under another
                // session. The GUI never offers another player's
                // character, so a refusal here means a hand-crafted
                // packet or a claim race — disconnect, as at
                // N_CONNECT. Check before the name is committed.
                char switchowner[64];
                if(!rpg_account_owner(cq, switchowner, sizeof(switchowner)))
                {
                    sendf(sender, 1, "ris", N_RPG_LOGINFAIL, "notloggedin");
                    conoutf("rpg: client %d refused switch to '%s' (not logged in)", sender, text);
                    disconnect_client(sender, DISC_KICK);
                    break;
                }
                if(rpg::connected() && !rpg::char_canenter(switchowner, text))
                {
                    sendservmsgf(sender, "That character belongs to another player.");
                    conoutf("rpg: client %d refused switch to '%s' (another player's character)", sender, text);
                    disconnect_client(sender, DISC_KICK);
                    break;
                }
                if(rpg_name_online(text, sender))
                {
                    sendservmsgf(sender, "That character is already online.");
                    conoutf("rpg: client %d refused switch to '%s' (already online)", sender, text);
                    disconnect_client(sender, DISC_KICK);
                    break;
                }
                // Character switch (Dec 1 .157 playtest: the pause
                // menu disconnected to log in again; it now stays
                // connected and this handler saves the OUTGOING
                // character before the rename below. On a dedicated
                // server this handler runs first and the save is the
                // real session position. On a listen server
                // rpg_enterworld queues N_SWITCHNAME but calls
                // changemap synchronously, so by the time this runs
                // the map change has already saved the position under
                // the old name and then reset it to the -1e10
                // sentinel (mapchange/reset/respawn); saving the
                // sentinel would overwrite that good save, so only
                // save here when the position is real (verified
                // headless Dec 1: unguarded, SwitchA saved -1e10).
                if(cq->state.o.x > -1e9f && cq->state.o.y > -1e9f && cq->state.o.z > -1e9f)
                    rpg::ondisconnect(cq->name, smapname, cq->state.o.x, cq->state.o.y, cq->state.o.z, 0.0f);
                copystring(cq->name, text, MAXNAMELEN+1);
                QUEUE_STR(cq->name);
                // RPG character switch (Nov 15, Note 113 phantom cape):
                // the name IS the character key, so a switch loads the new
                // character's state from the DB and re-broadcasts its
                // equipped weapon and armor. Without this the server keeps
                // the old character's state and never re-sends, so clients
                // keep rendering the old character's cape and armor.
                // Idempotent: a same-name switch just reloads the same
                // character and re-sends the same state.
                rpg::onconnect(cq->name, switchowner);
                // RPG character switch (Nov 15, Note 116 Warrior model):
                // the server is the authority on appearance. Re-resolve
                // the playermodel from the new character's stored model
                // dir and broadcast it, so the client's render agrees
                // with the character it just loaded. Without this the
                // server keeps the previous character's playermodel and
                // its spawn/init messages overwrite the client's correct
                // model: the Warrior rendered as a Ranger (weapon in the
                // left hand, no Warrior armor) after switching from one.
                {
                    char modeldir[64]; modeldir[0] = '\0';
                    if(rpg::charmodel(cq->name, modeldir, sizeof(modeldir)) && modeldir[0])
                    {
                        int pm = rpg_modelidx(modeldir);
                        if(pm >= 0)
                        {
                            cq->state.playermodel = pm;
                            rpg_sendappear(cq, pm);
                        }
                        else conoutf("rpg: appear: model '%s' for '%s' not registered, keeping playermodel %d", modeldir, cq->name, cq->state.playermodel);
                    }
                    else conoutf("rpg: appear: no model dir for '%s', keeping playermodel %d", cq->name, cq->state.playermodel);
                }
                rpg_sendvwep(cq);
                rpg_sendarmor(cq);
                // Character switch (Dec 1 .157 playtest): push the new
                // character's HP cap + inventory to the client now, the
                // same as connect, instead of waiting for the map-load
                // path to catch the sheet up.
                rpg_applyspawnhealth(cq);
                if(rpg::mapactive(smapname)) sendf(cq->clientnum, 1, "ri2", N_RPG_HPMAX, cq->state.maxhealth);
                rpg_syncinv(cq);
                rpg_friendonline_push(cq); // Chat Phase B: switched character came online
                break;
            }

            case N_SWITCHTEAM:
            {
                getstring(text, p);
                filtertext(text, text, false, MAXTEAMLEN);
                if(strcmp(ci->team, text) && m_teammode && (!smode || smode->canchangeteam(ci, ci->team, text)))
                {
                    if(ci->state.state==CS_ALIVE) suicide(ci);
                    copystring(ci->team, text);
                    aiman::changeteam(ci);
                    sendf(-1, 1, "riisi", N_SETTEAM, sender, ci->team, ci->state.state==CS_SPECTATOR ? -1 : 0);
                }
                break;
            }

            case N_MAPVOTE:
            case N_MAPCHANGE:
            {
                getstring(text, p);
                filtertext(text, text, false);
                int reqmode = getint(p);
                if(type!=N_MAPVOTE) break;
                vote(text, reqmode, sender);
                break;
            }

            case N_CLEARVOTE:
            {
                if(ci && ci->mapvote[0])
                {
                    ci->mapvote[0] = 0;
                    ci->modevote = -1;
                    sendf(-1, 1, "ri2", N_CLEARVOTE, ci->clientnum); //TODO: Queue instead?
                }
                break;
            }

            case N_ITEMLIST:
            {
                if((ci->state.state==CS_SPECTATOR && ci->privilege < PRIV_MASTER && !ci->local) || !notgotitems || strcmp(ci->clientmap, smapname)) { while(getint(p)>=0 && !p.overread()) getint(p); break; }
                int n;
                while((n = getint(p))>=0 && n<MAXENTS && !p.overread())
                {
                    server_entity se = { NOTUSED, 0, false };
                    while(sents.length()<=n) sents.add(se);
                    sents[n].type = getint(p);
                    if(canspawnitem(sents[n].type))
                    {
                        if(m_mp(gamemode) && delayspawn(sents[n].type)) sents[n].spawntime = spawntime(sents[n].type);
                        else sents[n].spawned = true;
                    }
                }
                notgotitems = false;
                break;
            }

            case N_EDITENT:
            {
                int i = getint(p);
                loopk(3) getint(p);
                int type = getint(p);
                loopk(5) getint(p);
                if(!ci || ci->state.state==CS_SPECTATOR) break;
                CHECK_EDITMUTE;
                QUEUE_MSG;
                bool canspawn = canspawnitem(type);
                if(i<MAXENTS && (sents.inrange(i) || canspawnitem(type)))
                {
                    server_entity se = { NOTUSED, 0, false };
                    while(sents.length()<=i) sents.add(se);
                    sents[i].type = type;
                    if(canspawn ? !sents[i].spawned : (sents[i].spawned || sents[i].spawntime))
                    {
                        sents[i].spawntime = canspawn ? 1 : 0;
                        sents[i].spawned = false;
                    }
                }
                break;
            }

            case N_EDITVAR:
            {
                int type = getint(p);
                getstring(text, p);
                switch(type)
                {
                    case ID_VAR: getint(p); break;
                    case ID_FVAR: getfloat(p); break;
                    case ID_SVAR: getstring(text, p);
                }
                if(!ci || ci->state.state==CS_SPECTATOR) break;
                CHECK_EDITMUTE;
                QUEUE_MSG;
                break;
            }

            case N_PING:
                if(ci && !ci->maploaded && ci->state.ai.type == ai::AI_TYPE_NONE)
                {
                    ci->maploaded = totalmillis;
                }
                sendf(sender, 1, "i2", N_PONG, getint(p));
                break;

            case N_CLIENTPING:
            {
                int ping = getint(p);
                if(ci)
                {
                    ci->ping = ping;
                    loopv(ci->bots) ci->bots[i]->ping = ping;
                }
                QUEUE_MSG;
                break;
            }

            case N_MASTERMODE:
            {
                int mm = getint(p);
                if((ci->privilege >= PRIV_MASTER || ci->local) && mm>=MM_OPEN && mm<=MM_PRIVATE)
                {
                    bool allow = (ci->privilege>=PRIV_ADMIN || ci->local) || (mastermask&(1<<mm));
#ifdef SERVER
                    if(lua::pushEvent("client.mastermode"))
                    {
                        lua_pushnumber(lua::L, ci->clientnum);
                        lua_pushnumber(lua::L, mm);
                        lua_call(lua::L, 2, 1);
                            int res = lua_tonumber(lua::L, 1);
                            if(res != -1)
                            {
                                allow = res == 0 ? false : true;
                            }
                        lua_pop(lua::L, 1);
                    }
#endif
                    if(allow)
                    {
                        mastermode = mm;
                        allowedips.shrink(0);
                        if(mm>=MM_PRIVATE)
                        {
                            loopv(clients) allowedips.add(getclientip(clients[i]->clientnum));
                        }
                        sendf(-1, 1, "rii", N_MASTERMODE, mastermode);
                    }
                    else
                    {
                        sendservmsgf(sender, "mastermode %d is disabled on this server", mm);
                    }
                }
                break;
            }

            case N_CLEARBANS:
            {
                if(ci->privilege >= PRIV_MASTER || ci->local)
                {
                    bannedips.shrink(0);
                    sendservmsg("cleared all bans");
                }
                break;
            }

            case N_KICK:
            {
                int victim = getint(p);
                getstring(text, p);
                filtertext(text, text);
                trykick(ci, victim, text);
                break;
            }

            case N_SPECTATOR:
            {
                int spectator = getint(p), val = getint(p);
                if(ci->privilege < PRIV_MASTER && !ci->local && (spectator!=sender || (ci->state.state==CS_SPECTATOR && mastermode>=MM_LOCKED))) break;
                clientinfo *spinfo = (clientinfo *)getclientinfo(spectator); // no bots
                if(!spinfo || spinfo->connectionState != CONNECTION_STATE_CONNECTED || (spinfo->state.state==CS_SPECTATOR ? val : !val)) break;

                if(spinfo->state.state!=CS_SPECTATOR && val) forcespectator(spinfo);
                else if(spinfo->state.state==CS_SPECTATOR && !val) unspectate(spinfo);

                if(cq && cq != ci && cq->ownernum != ci->clientnum) cq = NULL;
                break;
            }

            case N_SETTEAM:
            {
                int who = getint(p);
                getstring(text, p);
                filtertext(text, text, false, MAXTEAMLEN);
                if(ci->privilege < PRIV_MASTER && !ci->local) break;
                clientinfo *wi = getinfo(who);
                if(!m_teammode || !text[0] || !wi || wi->connectionState != CONNECTION_STATE_CONNECTED ||  !strcmp(wi->team, text)) break;
                if(!smode || smode->canchangeteam(wi, wi->team, text))
                {
                    if(wi->state.state==CS_ALIVE) suicide(wi);
                    copystring(wi->team, text, MAXTEAMLEN+1);
                }
                aiman::changeteam(wi);
                sendf(-1, 1, "riisi", N_SETTEAM, who, wi->team, 1);
                break;
            }

            case N_FORCEINTERMISSION:
                if(ci->local && !hasnonlocalclients()) startintermission();
                break;

            case N_RECORDDEMO:
            {
                int val = getint(p);
                if(ci->privilege< (restrictdemos ? PRIV_ADMIN: PRIV_MASTER) && !ci->local) break;
                demonextmatch = val!=0;
                defformatstring(msg)("demo recording is %s for next match", demonextmatch ? "enabled" : "disabled");
                sendservmsg(msg);
                break;
            }

            case N_STOPDEMO:
            {
                if(ci->privilege < (restrictdemos ? PRIV_ADMIN : PRIV_MASTER) && !ci->local) break;
                stopdemo();
                break;
            }

            case N_CLEARDEMOS:
            {
                int demo = getint(p);
                if(ci->privilege < (restrictdemos ? PRIV_ADMIN : PRIV_MASTER) && !ci->local) break;
                cleardemos(demo);
                break;
            }

            case N_LISTDEMOS:
                if(ci->privilege < PRIV_MASTER && !ci->local && ci->state.state==CS_SPECTATOR) break;
                listdemos(sender);
                break;

            case N_GETDEMO:
            {
                int n = getint(p);
                if(ci->privilege < PRIV_MASTER && !ci->local && ci->state.state==CS_SPECTATOR) break;
                senddemo(ci, n);
                break;
            }

            case N_GETMAP:
                if(rpg::bgmap(smapname) && ci && !ci->local && ci->state.ai.type == ai::AI_TYPE_NONE)
                {
                    // Manual BG map download (/getmap): fresh attempt
                    // budget, immediate push, spawn hold re-armed.
                    conoutf("bgmapsync: %s (%i) manual /getmap on %s", colorname(ci), ci->clientnum, smapname);
                    ci->bgsyncattempts = 0;
                    ci->bgsyncgaveup = false;
                    ci->bgsyncretryat = 0;
                    if(ci->bgsyncpacket) sendf(sender, 1, "ris", N_SERVMSG, "already sending map");
                    else bgmapsync_push(ci);
                }
                else if(!mapdata) sendf(sender, 1, "ris", N_SERVMSG, "no map to send");
                else if(ci->getmap) sendf(sender, 1, "ris", N_SERVMSG, "already sending map");
                else
                {
                    sendservmsgf("[%s is getting the map]", colorname(ci));
                    if((ci->getmap = sendfile(sender, 2, mapdata, "ri", N_SENDMAP)))
                        ci->getmap->freeCallback = freegetmap;
                    ci->needclipboard = totalmillis ? totalmillis : 1;
                }
                break;

            case N_NEWMAP:
            {
                int size = getint(p);
                if(ci->privilege < PRIV_MASTER && !ci->local && ci->state.state==CS_SPECTATOR) break;
                if(size>=0)
                {
                    smapname[0] = '\0';
                    resetitems();
                    notgotitems = false;
                    if(smode) smode->newmap();
                }
                QUEUE_MSG;
                break;
            }

            case N_SETMASTER:
            {
                int target = getint(p);
                int val = getint(p);
                getstring(text, p);
                setmaster(ci, val!=0, target, text);
                // don't broadcast the master password
                break;
            }

            case N_REQADDAI:
            {
                int type = getint(p);
                aiman::reqadd(ci, (ai::AiType)type, getint(p));
                break;
            }

            case N_REQDELAI:
            {
                int type = getint(p);
                aiman::reqdel(ci, (ai::AiType)type);
                break;
            }

            case N_BOTLIMIT:
            {
                int limit = getint(p);
                if(ci) aiman::setbotlimit(ci, limit);
                break;
            }

            case N_BOTBALANCE:
            {
                int balance = getint(p);
                if(ci) aiman::setbotbalance(ci, balance!=0);
                break;
            }

            case N_PAUSEGAME:
            {
                int val = getint(p);
                if(ci->privilege < (restrictpausegame ? PRIV_ADMIN : PRIV_MASTER) && !ci->local) break;
                pausegame(val > 0, ci);
                break;
            }

            case N_GAMESPEED:
            {
                int val = getint(p);
                if(ci->privilege < (restrictgamespeed ? PRIV_ADMIN : PRIV_MASTER) && !ci->local) break;
                changegamespeed(val, ci);
                break;
            }

            case N_COPY:
                ci->cleanclipboard();
                ci->lastclipboard = totalmillis ? totalmillis : 1;
                goto genericmsg;

            case N_PASTE:
                if(ci->state.state!=CS_SPECTATOR) sendclipboard(ci);
                goto genericmsg;

            case N_CLIPBOARD:
            {
                int unpacklen = getint(p), packlen = getint(p);
                ci->cleanclipboard(false);
                if(ci->state.state==CS_SPECTATOR)
                {
                    if(packlen > 0) p.subbuf(packlen);
                    break;
                }
                if(packlen <= 0 || packlen > (1<<16) || unpacklen <= 0)
                {
                    if(packlen > 0) p.subbuf(packlen);
                    packlen = unpacklen = 0;
                }
                packetbuf q(32 + packlen, ENET_PACKET_FLAG_RELIABLE);
                putint(q, N_CLIPBOARD);
                putint(q, ci->clientnum);
                putint(q, unpacklen);
                putint(q, packlen);
                if(packlen > 0) p.get(q.subbuf(packlen).buf, packlen);
                ci->clipboard = q.finalize();
                ci->clipboard->referenceCount++;
                break;
            }

            case N_ONFIRE:
            {
                int cattacker = getint(p);
                int cvictim = getint(p);
                int gun = getint(p);
                /*int id = */(void)getint(p); // ? TODO
                int on = getint(p);

                clientinfo *ti = getinfo(cattacker);
                clientinfo *vi = getinfo(cvictim);

                // No PvP outside battlegrounds (Dec 13, Ed): a player
                // cannot set another player on fire in the RPG world
                // either - the burn damage is already dropped in
                // dodamage(), this stops the flames themselves.
                if(on && ti && vi && !rpg_worldnopvp(vi, ti) && ti->state.state==CS_ALIVE && vi->state.state==CS_ALIVE && (ti==cq || ti->ownernum==cq->clientnum) && vi->state.burnmillis<(gamemillis-200))
                {
                    vi->state.onfire = true;
                    vi->state.lastburnpain = 0;
                    vi->state.burnmillis = gamemillis;
                    vi->state.fireattacker = ti;
                    sendfnear(vi->state.o, RPG_NEAR_RADIUS, 1, -1, "ri5", N_SETONFIRE, cattacker, cvictim, gun, 1);
                }
                else if (!on && vi && (vi==cq || vi->ownernum==cq->clientnum))
                {
                    vi->state.onfire = false;
                    sendfnear(vi->state.o, RPG_NEAR_RADIUS, 1, -1, "ri5", N_SETONFIRE, cvictim, cvictim, gun, 0);
                }
                break;
            }

            case N_RADIOALL:
            {
                getstring(text, p);
                filtertext(text, text, false);
                if (text[0] && ci->state.state != CS_SPECTATOR) sendf(-1, 1, "riis", N_RADIOALL, ci->clientnum, text);
                break;
            }

            case N_RADIOTEAM:
            {
                getstring(text, p);
                //filtertext(text, text, false);
                if (text[0] && ci->state.state != CS_SPECTATOR) loopv(clients)
                {
                    clientinfo *t = clients[i];
                    if(t==cq || t->state.state==CS_SPECTATOR || t->state.ai.type != ai::AI_TYPE_NONE || strcmp(cq->team, t->team)) continue;
                    sendf(t->clientnum, 1, "riis", N_RADIOTEAM, cq->clientnum, text);
                }
                break;
            }

            case N_BUY:
            {
                int item = getint(p);

                // survival shop: buying is allowed while alive, or while the dmsp intermission shop is open
                bool canshop = ci->state.state == CS_ALIVE || (m_dmsp && dmspmode.shopopen);
                if(canshop && item >= 0 && item < game::BA_NUM)
                {
                    // damage upgrade has a scaling price per level; the table holds the level-1 price
                    int guts = (item==game::BA_DAMAGE) ? 600*(ci->dmglevel+1) : game::buyablesprices[item];
                    bool denied = false;
                    if(item==game::BA_DAMAGE && ci->dmglevel >= 10) { sendservmsgf(ci->clientnum, "\f2damage upgrade maxed out"); denied = true; }
                    if(item==game::BA_EXTRALIFE && ci->extralives >= 3) { sendservmsgf(ci->clientnum, "\f2no more extra lives can be banked"); denied = true; }
                    if(!denied && ci->state.guts>=guts)
                    {
                        gamestate &gs = ci->state;
                        gs.guts -= guts;

                        switch (item)
                        {
                            case game::BA_AMMO:
                            {
                                const playerclassinfo &pci = game::getplayerclassinfo(&gs);
                                loopi(WEAPONS_PER_CLASS) gs.ammo[pci.weap[i]] = min(gs.ammo[pci.weap[i]] + GUN_AMMO_MAX(pci.weap[i])/2, GUN_AMMO_MAX(pci.weap[i]));
                                break;
                            }

                            case game::BA_AMMOD:
                            {
                                const playerclassinfo &pci = game::getplayerclassinfo(&gs);
                                loopi(WEAPONS_PER_CLASS) gs.ammo[pci.weap[i]] = GUN_AMMO_MAX(pci.weap[i]);
                                break;
                            }

                            case game::BA_HEALTH:
                                gs.health = min(gs.health + gs.maxhealth/2, gs.maxhealth);
                                break;

                            case game::BA_HEALTHD:
                                gs.health = gs.maxhealth;
                                break;

                            case game::BA_ARMOURG:
                            case game::BA_ARMOURY:
                                gs.armourtype = (item==game::BA_ARMOURY)? A_YELLOW: A_GREEN;
                                gs.armour = (item==game::BA_ARMOURY)? 200: 100;
                                break;

                            case game::BA_QUAD:
                            case game::BA_QUADD:
                                gs.quadmillis = (item==game::BA_QUADD)? 60000: 30000;
                                break;

                            case game::BA_SUPPORT:
                            case game::BA_SUPPORTD:
                                //spawnsupport((item==game::BA_SUPPORTD)? 6: 3);
                                break;

                            case game::BA_DAMAGE:
                                ci->dmglevel++;
                                ci->dmgmult = 100 + 10*ci->dmglevel; // +10% outgoing damage per level
                                sendservmsgf(ci->clientnum, "\f2damage upgraded to %d%%", ci->dmgmult);
                                break;

                            case game::BA_EXTRALIFE:
                                ci->extralives++;
                                sendservmsgf(ci->clientnum, "\f2extra life banked (%d total) - death will consume one instead of ending your run", ci->extralives);
                                break;

                            case game::BA_QUADR:
                                // banked: quadmillis is armed at the NEXT round start so none is wasted in the shop
                                ci->pendingquad++;
                                sendservmsgf(ci->clientnum, "\f2quad damage armed for next round (%d banked)", ci->pendingquad);
                                break;
                            default:
                                DEBUG_ERROR("Invalid buyable: %i from %i", item, ci->clientnum);
                                break;
                        }

                        if(item==game::BA_QUADR)
                        {
                            // banked quad: do NOT broadcast N_BUY now (that would start the
                            // quad timer during the shop). Just sync guts; the quad is armed
                            // by a price-0 N_BUY at the next round start.
                            sendf(ci->ownernum, 1, "ri3", N_GUTS, ci->clientnum, ci->state.guts);
                        }
                        else sendfnear(ci->state.o, RPG_NEAR_RADIUS, 1, -1, "ri4", N_BUY, ci->clientnum, item, guts);
                    }
                }
                break;
            }

            #define PARSEMESSAGES 1
            #include "gamemode/capture.h"
            #include "gamemode/ctf.h"
            #include "gamemode/infection.h"
            #include "gamemode/dmsp.h"
            #undef PARSEMESSAGES

            case N_SERVER_COMMAND:
            {
                int req = getint(p);
                int argc = getint(p);

                if(argc < 1 || ci == NULL) return;
                vector<char *> args;
                loopi(argc)
                {
                    getstring(text, p);
                    if(argc < 10) args.add(newstring(text));
                }

                conoutf("%s executed %s (argc: %i)", colorname(ci), args[0], argc);

                string result = "error \"unkown command\"";

                #ifdef SERVER
                if(lua::pushEvent("client.command"))
                {
                    lua_pushnumber(lua::L, ci->clientnum);
                    lua_pushnumber(lua::L, args.length());
                    loopv(args)
                    {
                        lua_pushstring(lua::L, args[i]);
                    }
                    lua_call(lua::L, 2+args.length(), 1);
                        const char *str = lua_tostring(lua::L, -1);
                        if(str) copystring(result, str);
                    lua_pop(lua::L, 1);
                }
                else
                #endif
                if(0 == strcmp(args[0], "bots.add"))
                {
                    if(args.length() < 2)
                    {
                        copystring(result, "error \"Not enough arguments\"");
                    }
                    else
                    {
                        int skill = atoi(args[1]);
                        aiman::reqadd(ci, ai::AI_TYPE_BOT, skill);
                        copystring(result, "added bot");
                    }
                }

                sendf(ci->clientnum, 1, "riis", N_SERVER_COMMAND, req, (const char *)result);

                args.deletearrays();
            }
                break;

            case -1:
                disconnect_client(sender, DISC_MSGERR);
                return;

            case -2:
                disconnect_client(sender, DISC_OVERFLOW);
                return;

            default: genericmsg:
            {
                int size = server::msgsizelookup(type);
                if(size<=0) { disconnect_client(sender, DISC_MSGERR); return; }
                loopi(size-1) getint(p);
                if(type>=N_EDITENT && type<=N_EDITVAR)
                {
                    CHECK_EDITMUTE;
                }
                // Server stability step 2 (Nov 28): N_DROPFLAG, N_SCOREFLAG,
                // N_RETURNFLAG, N_RESETFLAG and N_INVISFLAG are
                // server-to-client-only flag broadcasts — the server has no
                // handlers for them (ctf.h client branch). A client sending
                // one used to get it relayed verbatim to every human, and
                // receiving clients applied it unchecked (spoofed flag
                // drops, scores, returns, resets). Drop them here with a
                // log line. Legitimate clients only ever send
                // N_TRYDROPFLAG / N_TAKEFLAG / N_INITFLAGS. Drop-only, not
                // a disconnect: a spoofed display packet is not a
                // malformed stream.
                if(type == N_DROPFLAG || type == N_SCOREFLAG || type == N_RETURNFLAG ||
                   type == N_RESETFLAG || type == N_INVISFLAG)
                {
                    if(cq) conoutf("server: dropped spoofed flag packet %d from '%s'", type, cq->name);
                    else conoutf("server: dropped spoofed flag packet %d from unknown client", type);
                    break;
                }
                if(ci && cq && (ci != cq || ci->state.state!=CS_SPECTATOR)) { QUEUE_AI; QUEUE_MSG; }
                break;
            }
        }
    }

    int laninfoport() { return RR_LANINFO_PORT; }
    int serverinfoport(int servport) { return servport < 0 ? RR_SERVINFO_PORT : servport+1; }
    int serverport(int infoport) { return infoport < 0 ? RR_SERVER_PORT : infoport-1; }
    const char *defaultmaster() { return RR_MASTER_HOST; }
    int masterport() { return RR_MASTER_PORT; }
    int numchannels() { return 3; }

    #include "extinfo.h"

    void serverinforeply(ucharbuf &req, ucharbuf &p)
    {
        if(req.remaining() && !getint(req))
        {
            extserverinforeply(req, p);
            return;
        }

        putint(p, numclients(-1, false, true));
        putint(p, gamepaused || gamespeed != 100 ? 7 : 5);                   // number of attrs following
        putint(p, PROTOCOL_VERSION);    // generic attributes, passed back below
        putint(p, gamemode);
        putint(p, m_timed ? max((gamelimit - gamemillis)/1000, 0) : 0);
        putint(p, maxclients);
        putint(p, serverpass[0] ? MM_PASSWORD : (!m_mp(gamemode) ? MM_PRIVATE : (mastermode || mastermask&MM_AUTOAPPROVE ? mastermode : MM_AUTH)));
        if(gamepaused || gamespeed != 100)
        {
            putint(p, gamepaused ? 1 : 0);
            putint(p, gamespeed);
        }
        sendstring(smapname, p);
        sendstring(serverdesc, p);
        sendserverinforeply(p);
    }

    bool servercompatible(char *name, char *sdec, char *map, int ping, const vector<int> &attr, int np)
    {
        return attr.length() && attr[0]==PROTOCOL_VERSION;
    }

    int protocolversion()
    {
        return PROTOCOL_VERSION;
    }

    #include "ai/aiman.h"
}

#ifdef SERVER

EXPORT(int getPrivilege(int cn))
{
    server::clientinfo *ci = (server::clientinfo *)getclientinfo(cn);
    return ci ? ci->privilege : -1;
}

EXPORT(unsigned long getIp(int cn))
{
    return ntohl(getclientip(cn));
}

EXPORT(const char *getDisplayName(int cn))
{
    server::clientinfo *ci = (server::clientinfo *)getclientinfo(cn);
    return ci ? colorname(ci) : NULL;
}

/**
 * Sends a message to the player specified with cn
 * \param cn The channel of the recipient or -1.
 * \param msg The message to send
 */
EXPORT(void sendServerMessageTo(int cn, const char *msg))
{
    server::sendservmsgf(cn, "%s", msg);
}

/**
 * Broadcasts a message to all players
 * \param msg The message to broadcast
 */
EXPORT(void sendServerMessage(const char *msg))
{
    server::sendservmsg(msg);
}

EXPORT(void sendMapTo(int cn))
{
    server::clientinfo *ci = (server::clientinfo *)getclientinfo(cn);
    if(ci && server::mapdata)
    {
        server::sendservmsgf(-1, "[%s is being sent the map]", colorname(ci));
        server::sendservmsgf(ci->clientnum, "[server sending map]");

        sendfile(ci->clientnum, 2, server::mapdata, "ri", N_SENDMAP);
        ci->needclipboard = totalmillis;
    }
}
#endif
