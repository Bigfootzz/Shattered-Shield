namespace ai
{
    namespace monster
    {
        enum { M_NONE = 0, M_SEARCH, M_HOME, M_ATTACKING, M_PAIN, M_SLEEP, M_AIMING };  // monster states
       
        struct MonsterAiInfo
        {
            int monsterstate;                   // one of M_*, M_NONE means human
            int tag;                            // Tag for triggers and so on
            fpsent *enemy;                      // monster wants to kill this entity
            float targetyaw;                    // monster wants to look in this direction
            int trigger;                        // millis at which transition to another monsterstate takes place
            vec attacktarget;                   // delayed attacks
            int anger;                          // how many times already hit by fellow monster
            vector<int> wproute;                // waypoint route toward the enemy, consumed from the back (Level 2)
            int lastrouteplan;                  // lastmillis when a waypoint route was last (re)planned
            physent *stacked;
            vec stackpos;
            bool counts;                        // does count for guts
            int lastshot;
            // --- RPG: Shattered Shield world-mob behaviour (Oct 20 rules) ---
            // Used only on RPG maps for level <= 10 types; stock modes never
            // read these. rpghome is the anchored spawn point, captured on
            // the first think of each life (lifesequence change = (re)spawn
            // or a server reset, both of which mean "fresh fight").
            vec rpghome;                        // anchored spawn point
            bool rpghomeknown = false;          // server assigned the anchor (N_RPG_MOBHOME)
            int rpglifeseq;                     // lifesequence rpghome belongs to (-1 = none)
            fpsent *rpgfoe;                     // player who last damaged this mob (retaliation)
            int rpgwandertimer = 0;              // millis when wander direction changes
            float rpgwanderyaw = 0;              // current wander direction
            int rpgmovetimer = 0;                // millis when move/pause phase flips (v0.1.18)
            bool rpgmoving = false;              // currently in move phase (v0.1.18)
            // --- Mob AI proposal 4 (Nov 17): wall-slide / stuck recovery ---
            vec rpgstuckpos;                     // position at the last stuck check
            int rpgstucktimer = 0;               // millis when the next stuck check runs
            float rpgsteeroffset = 0;            // yaw offset (deg) to slide along a wall; decays while moving freely
            // --- Mob AI Dec 16: sight aggro / leash / progress stuck ---
            int rpglastdamage = 0;               // millis this mob last took damage (foe-side leash grace)
            int rpgleashgrace = 0;               // no sight re-aggro until this millis (after a leash break)
            float rpgprogressdist = -1;          // horizontal distance to target at last progress check
            // --- Phase 1 MaNGOS behaviour layer (Dec 16) ---
            // Movement modes formalized (MotionMaster concept): exactly
            // one mode owns steering each tick in rpgthink. PATROL walks
            // rpgpatrol points when a spawn provides them; no spawn data
            // provides any yet, so patrol is a documented stub and idle
            // mobs use ROAM (wander inside the roam radius).
            enum { RPGMODE_ROAM = 0, RPGMODE_CHASE, RPGMODE_EVADE, RPGMODE_FLEE, RPGMODE_PATROL };
            int rpgmode = RPGMODE_ROAM;
            // Threat table: fixed-size, lives on the OWNING client (the
            // client that simulates this mob) because movement/target
            // selection are client-AI driven; the server owns HP/reset
            // only. Entries keyed by clientnum (pointer kept for use,
            // revalidated against clientnum + state every tick).
            struct RpgThreat { fpsent *foe; int clientnum; float threat; int lasttime; };
            RpgThreat rpgthreat[8];
            int rpgaggrodelayuntil = 0;          // respawn aggro delay: no sight aggro before this millis
            fpsent *rpgassistfoe = NULL;         // pending call-for-assistance target
            int rpgassistclientnum = -1;
            int rpgassisttime = 0;               // millis the assist join fires
            int rpgevadesince = 0;               // millis evade started (stuck-evade snap-home timeout)
            bool rpgfleed = false;               // already fled this fight (once per fight)
            int rpgfleetime = 0;                 // millis flee ends
            vec rpgfleedest = vec(0, 0, 0);      // where the flee is headed (ally pos / away point)
            float rpgbestclosedist = 1e18f;      // best effective distance to enemy this fight (anti-kite)
            int rpglastclose = 0;                // millis closing progress was last made
            int rpghphookfired = 0;              // bitmask of HP-threshold hooks already fired this fight
            vec rpgpatrol[4];                    // patrol waypoint stub (unused: no spawn data yet)
            int rpgpatrolcount = 0;
            int rpgpatrolidx = 0;
            // Navmesh (Dec 17): Detour straight-path waypoints toward dest
            vec rpgnavpoints[32];
            int rpgnavcount = 0, rpgnavidx = 0, rpgnavrepath = 0;
            vec rpgnavdest;

            MonsterAiInfo() :   monsterstate(M_SEARCH), tag(-1), enemy(NULL), targetyaw(0), trigger(0), attacktarget(0, 0, 0),
                                anger(0), lastrouteplan(0), stacked(NULL), stackpos(0, 0, 0), counts(true), lastshot(0),
                                rpghome(0, 0, 0), rpglifeseq(-1), rpgfoe(NULL), rpgstuckpos(0, 0, 0)
            {
                loopi(8) { rpgthreat[i].foe = NULL; rpgthreat[i].clientnum = -1; rpgthreat[i].threat = 0; rpgthreat[i].lasttime = 0; }
                loopi(4) rpgpatrol[i] = vec(0, 0, 0);
            }

            // monster AI is sequenced using transitions: they are in a particular state where
            // they execute a particular behaviour until the trigger time is hit, and then they
            // reevaluate their situation based on the current state, the environment etc., and
            // transition to the next state. Transition timeframes are parametrized by difficulty
            // level (skill), faster transitions means quicker decision making means tougher AI.

            void transition(fpsent *d, int _state, int _moving, int n, int r); // n = at skill 0, n/2 = at skill 10, r = added random factor
        };

        // Convert networked skill (same as bots use: 1-101), to local level 1-4
        inline int aiSkillToLevel(int skill)
        {
            return (skill-1)/25+1;
        }
        // And the other way around
        inline int aiLevelToSkill(int skill)
        {
            return (skill-1)*25;
        }

        struct MonsterAi : AiInterface
        {
            fpsent *bestenemy;
            bool monsterhurt, monsterwashurt;
            vec monsterhurtpos;
            MonsterAi() : bestenemy(NULL), monsterhurt(false), monsterhurtpos(0, 0, 0) {}
            void destroy(fpsent *d);
            void create(fpsent *d);

            void collide(fpsent *d, physent *o, const vec &dir);

            void hit(fpsent *d, fpsent *actor, int damage, const vec &vel, int gun);
            // RPG: think() replacement for world mobs on RPG maps
            // (Phase 1 behaviour layer). Only called when the map gate passes.
            void rpgthink(fpsent *d, MonsterAiInfo *ai, const ::monster::MonsterType &monsterType);
            void spawned(fpsent *d);
            void killed(fpsent *d, fpsent *e);

            void startThink();
            void think(fpsent *d, bool run);
            void endThink();

            void clear();
            void render(fpsent *d, float i);
        };

        // RPG: records that a human player damaged monster d: adds
        // threat (damage amount) and engages unless passive/evading.
        // Called from game::damaged on the client that owns the mob's AI.
        void notedamage(fpsent *d, fpsent *actor, int damage);
        // RPG: healing threat hook (healer gains threat on a mob engaged
        // with the healed player). No heal ability reaches the owning
        // client yet (potions are server-side), so this has no caller;
        // it exists so a future heal path has one obvious place to land.
        void noteheal(fpsent *d, fpsent *healer, int amount);
    }
}