// Shattered Shield RPG layer — persistence foundation (milestone steps 1+2).
//
// Purely additive to the engine: identity for this pass is the player's
// in-game name. Accounts/auth are a separate later system (see the gap map).
// The level table below is the single data-driven place for thresholds.
#pragma once

#include <cstddef>
#include <array>
#include <string>
#include <vector>
#include "items.h"
#include "gathering.h" // gathering nodes + skills (mining, Dec 29)

namespace rpg
{
    // XP awarded server-side per monster kill (Dec 27 leveling pacing):
    // scaled by monster level, 20 + 10/level (rat 30, zombie 40, imp 60,
    // puglin 80, juggernaut 120, forest giant 160). Was a flat 25 for
    // every monster, which made level 10 (6200 XP) a ~217-kill grind
    // after the 725 XP authored chain. With the Dec 27 quest XP raises
    // (chain 2100 XP) a fresh character reaches level 10 in roughly
    // 55 further imp kills after the chain: a 90-150 minute session.
    const int XP_PER_MONSTER_KILL = 25; // legacy fallback only
    inline int killxp(int monsterlevel) { return 20 + 10*(monsterlevel > 0 ? monsterlevel : 1); }
    // Highest level covered by the threshold table
    const int MAX_LEVEL = 50;

    struct charinfo
    {
        int level;
        int xp;
    };

    void init();        // open/create the character DB in the engine home dir; create schema
    void shutdown();    // close the DB (sqlite recovers cleanly if the process just exits)
    bool connected();   // true once init() has opened the DB
    const char *dbpath();

    // Character lifecycle. Returns true when the character already existed
    // (row loaded), false when it was created fresh with defaults.
    // No-login registration (v0.1.162, Dec 3, Ed: remove the sign-in
    // system): clientid is the persistent per-install client id sent
    // with N_RPG_HELLO (NULL/"" = legacy/bot path, no owner). With a
    // clientid, an unclaimed row (owner "") is claimed for it (cap
    // permitting) and a row owned by another client refuses (false).
    // Callers pre-check with char_canenter so a refusal never strands
    // a connected client; this is the backstop.
    bool onconnect(const char *name, const char *clientid = NULL);
    // --- no-login ownership (v0.1.162, Dec 3): identity is the
    // persistent per-install client id, NOT an account. The server
    // stores it in characters.owner ("" = unclaimed, i.e. created
    // before the login removal or by the legacy/bot path). The NAME is
    // the unique key (characters.name PRIMARY KEY): a server-side
    // create enforces name uniqueness, and a delete frees the name.
    // charowner reads the owner ("" when unclaimed, false when no row).
    // charcount_owner counts owned non-bot characters (cap 3).
    // char_canenter: the named character may load under this clientid
    // (owned by it, unclaimed, or not yet created; "" clientid is the
    // legacy/bot path and always passes). claimchar_owner binds an
    // unclaimed character (cap enforced).
    bool charowner(const char *name, char *owner, int max);
    int charcount_owner(const char *clientid);
    bool char_canenter(const char *clientid, const char *name);
    bool claimchar_owner(const char *clientid, const char *name);
    // charcreate_owner: server-side character creation (WoW-style name
    // check). reason 0 = created, 1 = name taken ("not available"),
    // 2 = 3-character cap reached. An already-owned row is a no-op
    // success (re-register is idempotent). chardelete_owner deletes
    // only a row owned by this clientid (strict: legacy unclaimed rows
    // are NOT deletable until claimed). charlist_owner lists this
    // client's characters, claiming matching legacy rows named in
    // localnames first (the one-time migration for pre-removal rows:
    // the client's local DB names its own characters, so a matching
    // unclaimed server row is claimed for this client, cap permitting).
    // Returns the count; names/levels/archetypes/models filled to max.
    int charcreate_owner(const char *name, const char *archetype, const char *model, const char *clientid, int &reason);
    bool chardelete_owner(const char *name, const char *clientid);
    int charlist_owner(const char *clientid, const char **localnames, int nlocal, char names[][64], int *levels, char archetypes[][32], char models[][64], int max);
    // Behind-scenes local import (Dec 12): register a local-only
    // character for this client, preserving supplied progression.
    // Never steals or overwrites an existing row; unclaimed rows are
    // claimed as-is. Returns true when the row is owned by clientid.
    // Delete tombstones (Dec 23 2026): chardelete_owner records the
    // deleted name in rpg_char_tombstones and this import (and
    // claimchar_owner) refuse tombstoned names, so a stale local
    // row cannot resurrect a deleted character on a charlist
    // refresh. Only a successful manual charcreate_owner clears a
    // tombstone, keeping the name reusable by hand.
    bool charimport_owner(const char *name, int level, int xp, int copper, int embers, const char *archetype, const char *model, const char *hotbar, const char *clientid);
    // --- accounts (protocol 280, Dec 12): online-only login. The
    // accounts table is keyed by lower-cased username; passwords
    // are stored as iterated SHA-256 over a per-account salt, the
    // reset code and the session token only as hashes (token with
    // an expiry). account_login modes mirror the wire: 0 login
    // (secret=password), 1 create (secret=password), 2 token
    // login (secret=token), 3 reset (secret=reset code,
    // extra=new password). Returns 1 on success (outuser = stored
    // lower-case username, outtoken = fresh session token,
    // outreset = new plain reset code on create/reset, else "")
    // and 0 on failure with a reason CODE in reason
    // (badusername/weakpassword/usertaken/badcredentials/
    // badtoken/badresetcode/servererror). Username 3-24 chars
    // [A-Za-z0-9_], password >= 6. Every success rotates the
    // token, so a remembered token works across a battleground
    // redirect reconnect and nowhere else once reused.
    // account_logout revokes the stored token. The owner string
    // for characters is "acct:<username>": the *_owner functions
    // above take it in their clientid parameter.
    // account_transfer_clientid moves rows owned by the raw
    // per-install client id to the account owner, cap 3, and
    // never touches rows owned by anyone else; returns moved.
    int account_login(int mode, const char *username, const char *secret, const char *extra, char *outuser, int outusermax, char *outtoken, int outtokenmax, char *outreset, int outresetmax, char *reason, int reasonmax);
    bool account_logout(const char *username);
    int account_transfer_clientid(const char *clientid, const char *owner);
    // Battlegrounds (v0.1.40, Slice 3): set a character's archetype row
    // (bots are created by onconnect with an empty archetype; the class
    // gate in rpg_cast reads this column). No-op when the row is missing.
    bool setarchetype(const char *name, const char *arch);
    // Battlegrounds (bot weapon fix, Nov 10): set a character's model
    // (appearance) row. Bots are created by onconnect with an empty
    // appearance, so classfor() falls back to nothing and the class
    // weapon equip in bg_fillbots can be refused by the weapon gate,
    // leaving the bot on a wrong-model default weapon (mace/sword).
    // Setting the model to match the archetype makes the class
    // derivation (archetype, then model) and the weapon gate agree.
    // No-op when the row is missing.
    bool setmodel(const char *name, const char *model);
    // Bot flag (Nov 13, v0.1.99 playtest: bots on the select screen).
    // Marks a character row as a bot (battleground / world bot) so the
    // character select filter can exclude it by data instead of by name.
    // Set by bg_fillbots right after onconnect creates the bot row.
    // No-op when the row is missing.
    bool setbot(const char *name, bool bot);
    // Action-bar assignment (Nov 27, Ed: Spells panel CAST replaced by an
    // assign-to-bar control, WoW spellbook style). Per-character hotbar
    // layout, stored in the characters.hotbar column as CSV of 10 ability
    // ids (slot 1..10, -1 = unassigned). Resolved map: an assigned ability
    // takes its chosen slot; any other slot keeps the class auto-fill
    // (classabilities order), except an auto-filled ability that is
    // assigned elsewhere is suppressed there, so no ability appears twice.
    // Nothing assigned = today's fixed auto-fill, byte for byte.
    // gethotbar/sethotbar are the raw column access (fail closed when the
    // row/column is missing, same pattern as setarchetype/setmodel/setbot).
    // hotbarmap resolves the 10 slots for a character (-1 = empty slot);
    // hotbarability is the 1-based slot lookup. hotbarassign puts an owned
    // ability in the first free slot (returns false when the bar is full
    // or the ability is not in the character's class list); hotbarunassign
    // removes an assignment (auto-fill returns). hotbarslot returns the
    // 1-based assigned slot for an ability, or 0 when it is not assigned.
    // hotbarset (Dec 1, drag-and-drop step 1) writes ONE stored slot:
    // slot 1..10, ability -1 clears it, any other ability must be owned
    // (same checks as hotbarassign). A duplicate ability in two slots is
    // refused by swapping: the other slot takes this slot's old stored
    // value (or -1). Then sethotbar + cache reload, same as the others.
    bool hotbarset(const char *name, int slot, int ability);
    static const int HOTBAR_SLOTS = 10;
    bool gethotbar(const char *name, int *out, int max);
    bool sethotbar(const char *name, const int *slots, int n);
    int hotbarmap(const char *name, int *out, int max);
    int hotbarability(const char *name, int slot);
    bool hotbarassign(const char *name, int ability, int &slotout);
    bool hotbarunassign(const char *name, int ability);
    int hotbarslot(const char *name, int ability);
    void ondisconnect(const char *name, const char *map, float x, float y, float z, float yaw);
    // Reload quest + repeatable caches from the DB for an already-connected
    // client. Needed because onconnect runs before the first map change, so
    // the connect-time cache load ran with zero quest definitions and the
    // validquest filter dropped every stored row. Called after loadquests()
    // in changemap, once definitions exist; safe to repeat on later map
    // changes because quest/repeatable writes are write-through.
    void reloadquestcaches(const char *name);
    void savepos(const char *name, const char *map, float x, float y, float z, float yaw);

    // Award XP. Returns the new level, or -1 when the character is unknown
    // or the DB is closed. *leveledup is set true when a level threshold
    // was crossed (may be NULL). Persists immediately (crash-safe).
    int awardxp(const char *name, int amount, bool *leveledup = NULL);
    bool getstats(const char *name, int &level, int &xp);

    // Cumulative XP required to REACH the given level (2..MAX_LEVEL); -1 out of range.
    int xpforlevel(int level);

    // --- currency v1 (v0.1.23): copper/silver/gold, stored as total copper ---
    // 100 copper = 1 silver, 100 silver = 1 gold (1 gold = 10,000 copper).
    // Item `value` fields are in copper (potion 10c, sword 60c, etc.).
    // Sell price = value / 2 (rounded down), tunable later.
    // Starting copper for new characters: 50 (enough for potions, not gear).
    const int COPPER_PER_SILVER = 100;
    const int SILVER_PER_GOLD = 100;
    const int COPPER_PER_GOLD = 10000;
    const int STARTING_COPPER = 50;
    const int SELL_DIVISOR = 2; // sell price = value / SELL_DIVISOR
    int getcopper(const char *name);              // total copper, -1 when unknown
    int addcopper(const char *name, int amount);  // returns new total, -1 when unknown
    bool spendcopper(const char *name, int amount); // false when insufficient
    int sellprice(int itemidx);                   // value / SELL_DIVISOR, 0 when invalid
    // --- PvP currency (Oct 31): Embers, mirroring copper ---
    // Per-character balance (characters.embers); spent at Blasque only.
    int getembers(const char *name);              // total Embers, -1 when unknown
    int addembers(const char *name, int amount);  // returns new total, -1 when unknown
    void gm_audit(const char *event, const char *name, const char *detail);
    bool gm_grant_once(int ticket, const char *name, const char *action, const char *detail);
    bool spendembers(const char *name, int amount); // false when insufficient
    // --- class derivation for the PvP shop purchase gate (Oct 31) ---
    // Same derivation as the weapon equip gate (archetype first, model-dir
    // fallback); false on unknown class, and the caller fails closed.
    bool classforname(const char *name, char *out, int max);
    // --- vendor buy gate (Ed, Nov 13 vendor rule) ---
    // A vendor sells only items the buyer can use. Classed weapons
    // (weaponcat) and classed armor (armorclass) require the buyer's
    // class to match (same derivation as the equip gate: classforname,
    // archetype first, model-dir fallback). Unclassed items (rings,
    // necklaces, cape, puglin stick, etc.) are universal and sell to
    // all classes. Unknown buyer class or unknown item fails closed.
    // PvP (ember-price) items keep their own pvpclass gate in rpg_buy
    // and are NOT covered here.
    bool buyallowed(const char *name, const char *itemid);

    // --- ability layer v1 (milestone step 3): session state, server-authoritative ---
    // Mana and cooldowns live only for connected characters (cleared on
    // disconnect); they are NOT persisted to the DB. The server enforces all
    // of it — the client only asks to cast.
    bool getmana(const char *name, int &mana, int &maxmana);
    // True when the cooldown is ready AND marks it consumed; false sets waitms
    // (millis until ready). Call only after every other validation passes, so
    // failed casts never consume the cooldown.
    bool castready(const char *name, int ability, int now, int &waitms);
    bool spendmana(const char *name, int cost);  // false when mana < cost
    void regen(int now);                         // mana regen tick for all cached chars

    // --- mob behaviour + player regen (Oct 20 design, Dec 16 revision) ---
    // World mobs on RPG maps are anchored to their spawn point: they stay
    // within MOB_ROAM_RADIUS of home while idle. Dec 16 (Ed): ALL mobs
    // aggro on sight (reverses the Oct 20 passive rule) within
    // MOB_AGGRO_RANGE of the mob itself, or MOB_AGGRO_FAR in its front
    // cone, line of sight required. Ambient mobs (level <= 10) leash at
    // MOB_LEASH_RANGE from home; the foe side is loosened by
    // MOB_LEASH_FOE_EXTRA so ranged pulls work. The forest giant keeps
    // its tighter MOB_PERIMETER_RANGE (Nov 18 rule). Shared by the
    // client AI (movement) and the server (authoritative reset/regen),
    // hence constants live here.
    const float MOB_AGGRO_RANGE = 30.0f;  // sight aggro radius from the mob, any angle (equal level)
    const float MOB_AGGRO_FAR = 48.0f;    // sight aggro in the front cone (angle < 135, equal level)
    const float MOB_LEASH_RANGE = 120.0f; // ambient mob break-off distance from home
    const float MOB_LEASH_FOE_EXTRA = 60.0f; // foe may be this much farther before leash
    const float MOB_PERIMETER_RANGE = 60.0f; // forest giant perimeter (Nov 18 rule)
    const float MOB_ROAM_RADIUS = 12.0f;  // anchored home roam radius while idle

    // --- Phase 1 MaNGOS behaviour layer (Dec 16, Ed authorized) ---
    // Concepts reimplemented from MaNGOS-family design (GPL: no code
    // copied): react state per type, level-scaled aggro radius, respawn
    // aggro delay, threat table with 110/130 switch, evade state machine,
    // call-for-assistance, flee-to-assistance, unreachable anti-kite.
    // The table + pure helpers live here because BOTH sides need them:
    // the owning client runs movement/threat (MonsterAi::rpgthink), the
    // server owns HP/reset and must agree on leash/evade (server.cpp
    // rpg_behaveval / evade immunity in dodamage).
    enum MobReact { MOB_REACT_PASSIVE = 0, MOB_REACT_NEUTRAL, MOB_REACT_AGGRESSIVE };
    enum MobFlags
    {
        MOB_FLAG_NO_AGGRO = 1<<0,    // never aggro on sight (retaliation still applies unless passive)
        MOB_FLAG_NO_CALL_ASSIST = 1<<1, // never calls same-family help
        MOB_FLAG_NO_JOIN_ASSIST = 1<<2, // never answers a same-family call
        MOB_FLAG_FLEE_TO_ASSIST = 1<<3  // at low HP, flee toward same-family help once per fight
    };
    struct MobBehavior
    {
        int react;      // MobReact
        int flags;      // MobFlags bitmask
        int family;     // assist family id (0 = none; only same family assists)
        float leash;    // mob break-off distance from home (evade trigger)
        float foeextra; // foe may be this much farther from home before evade
        float roam;     // idle roam radius around home (0 = stands at home)
    };
    // Parallel to monstertypes[] in src/fpsgame/ai/monster.cpp:
    // zombie 1-7, rat, juggernaut, imp, puglin, forest giant. This table
    // REPLACES the old level<=10 passive gate: react/leash/roam are data.
    // Imps/puglins/giants aggressive (Ed, Dec 16); the rat is the neutral
    // critter example; quest NPCs are not monsters and never reach here.
    inline const MobBehavior &mobbehavior(int type)
    {
        static const MobBehavior table[] =
        {
            { MOB_REACT_AGGRESSIVE, 0, 1, MOB_LEASH_RANGE, MOB_LEASH_FOE_EXTRA, MOB_ROAM_RADIUS }, // zombie 1 (incl. Rotting Champion)
            { MOB_REACT_AGGRESSIVE, 0, 1, MOB_LEASH_RANGE, MOB_LEASH_FOE_EXTRA, MOB_ROAM_RADIUS }, // zombie 2
            { MOB_REACT_AGGRESSIVE, 0, 1, MOB_LEASH_RANGE, MOB_LEASH_FOE_EXTRA, MOB_ROAM_RADIUS }, // zombie 3
            { MOB_REACT_AGGRESSIVE, 0, 1, MOB_LEASH_RANGE, MOB_LEASH_FOE_EXTRA, MOB_ROAM_RADIUS }, // zombie 4
            { MOB_REACT_AGGRESSIVE, 0, 1, MOB_LEASH_RANGE, MOB_LEASH_FOE_EXTRA, MOB_ROAM_RADIUS }, // zombie 5
            { MOB_REACT_AGGRESSIVE, 0, 1, MOB_LEASH_RANGE, MOB_LEASH_FOE_EXTRA, MOB_ROAM_RADIUS }, // zombie 6
            { MOB_REACT_AGGRESSIVE, 0, 1, MOB_LEASH_RANGE, MOB_LEASH_FOE_EXTRA, MOB_ROAM_RADIUS }, // zombie 7
            { MOB_REACT_NEUTRAL, MOB_FLAG_NO_CALL_ASSIST|MOB_FLAG_NO_JOIN_ASSIST, 2, MOB_LEASH_RANGE, MOB_LEASH_FOE_EXTRA, MOB_ROAM_RADIUS }, // rat
            { MOB_REACT_AGGRESSIVE, MOB_FLAG_NO_CALL_ASSIST|MOB_FLAG_NO_JOIN_ASSIST, 3, MOB_LEASH_RANGE, MOB_LEASH_FOE_EXTRA, MOB_ROAM_RADIUS }, // juggernaut
            { MOB_REACT_AGGRESSIVE, 0, 4, MOB_LEASH_RANGE, MOB_LEASH_FOE_EXTRA, MOB_ROAM_RADIUS }, // imp (pack: calls + joins)
            { MOB_REACT_AGGRESSIVE, MOB_FLAG_FLEE_TO_ASSIST, 5, MOB_LEASH_RANGE, MOB_LEASH_FOE_EXTRA, MOB_ROAM_RADIUS }, // puglin (flees to help)
            { MOB_REACT_AGGRESSIVE, MOB_FLAG_NO_CALL_ASSIST|MOB_FLAG_NO_JOIN_ASSIST, 6, MOB_PERIMETER_RANGE, 0, 0 }, // forest giant (perimeter, stands home)
        };
        if(type < 0 || type >= (int)(sizeof(table)/sizeof(table[0]))) type = 0;
        return table[type];
    }
    const int MOB_RESPAWN_AGGRO_DELAY_MS = 5000; // no sight aggro for 5s after (re)spawn/reset
    const float MOB_ASSIST_RADIUS = 48.0f;       // same-family call-for-assistance radius
    const int MOB_ASSIST_DELAY_MS = 1500;        // helpers join this long after the call
    const float MOB_FLEE_SEEK_RADIUS = 240.0f;   // fleeing mob looks this far for same-family help
    const int MOB_FLEE_HP_PCT = 20;              // flee at/below this % HP (once per fight)
    const int MOB_FLEE_MS = 7000;                // flee duration before turning back
    const int MOB_UNREACHABLE_MS = 8000;         // no closing progress this long -> evade (anti-kite)
    const float MOB_THREAT_INITIAL = 10.0f;      // threat seeded on sight/assist aggro
    // Level-scaled aggro radius (MaNGOS concept: ~20yd equal level,
    // +-1yd per level diff, floored). Adapted: 30u any-angle at equal
    // level, +-1.5u per level of (mob - player), clamped [10, 60]; the
    // front-cone radius is 1.6x that, clamped [16, 96]. Low-level
    // players fear giants; high-level players walk past imps.
    inline float mobaggroany(int moblevel, int playerlevel)
    {
        int diff = moblevel - playerlevel;
        if(diff > 25) diff = 25;
        if(diff < -25) diff = -25;
        float r = MOB_AGGRO_RANGE + 1.5f*diff;
        return r < 10.0f ? 10.0f : (r > 60.0f ? 60.0f : r);
    }
    inline float mobaggrofar(int moblevel, int playerlevel)
    {
        float r = mobaggroany(moblevel, playerlevel)*1.6f;
        return r < 16.0f ? 16.0f : (r > 96.0f ? 96.0f : r);
    }
    // Threat switch rule (MaNGOS concept): a challenger must exceed the
    // current target's threat by 10% in melee range, 30% at range, so
    // the mob does not flip-flop between near-equal attackers.
    inline bool mobthreatswitch(float current, float challenger, bool challengermelee)
    {
        if(current <= 0) return challenger > 0;
        return challenger > current*(challengermelee ? 1.10f : 1.30f);
    }
    // Out-of-combat regen: no damage dealt or taken for REGEN_DELAY_MS, then
    // health and mana climb at REGEN_RATE_PCT of max per second (min
    // REGEN_RATE_MIN points/s) back to full. Wisdom's in-combat mana regen
    // is separate and unchanged.
    const int REGEN_DELAY_MS = 5000; // Dec 27: was 10000, rests ran 12-40s
    const int REGEN_RATE_PCT = 3; // Dec 27: was 2
    const int REGEN_RATE_MIN = 2;
    // Combat bookkeeping for the regen rule (session-only, like mana).
    void notecombat(const char *name, int now); // stamp last damage dealt/taken
    int lastcombat(const char *name);           // millis of last combat, -1 when unknown

    // --- test-only monster pinning (milestone step 3) ---
    // Lets the scripted harness park a monster at the caster server-side.
    // The owning client still simulates/renders it at its own spawn point,
    // but the server ignores its N_POS while pinned, so ability targeting
    // (which is server-side) sees the pinned position. Cleared on death.
    void pinmonster(int clientnum);
    void unpinmonster(int clientnum);
    bool ispinmonster(int clientnum);

    // --- inventory & equipment v1 (milestone step 4): server state ---
    // The RPG layer is active on the RPG maps only (world + battleground).
    // Equipment effects (weapon damage, armor) and loot apply there and only
    // there, so FPS-mode behavior on other maps is never altered.
    bool mapactive(const char *map);
    // Battleground maps only (subset of mapactive). NPC models never
    // render there (v0.1.47 notes fix 2): the RPG NPC table belongs to
    // the world, so even a stale table entry cannot put a vendor on a
    // battleground map.
    bool bgmap(const char *map);

    struct itemstack { int item; int count; }; // item = index into the items table

    static const int BAG_SLOTS = 48; // fixed bag slots 0..47 (Dec 1, Ed's word): gaps persist, drag places / swaps by slot

    // All server-side and server-validated. Mutations persist write-through.
    bool additem(const char *name, const char *itemid, int count);    // false: unknown item/char, or bag full (no free slot)
    bool removeitem(const char *name, const char *itemid, int count);// false: not enough
    int itemcount(const char *name, const char *itemid);
    bool getinventory(const char *name, itemstack *out, int maxout, int &n); // session cache; emits exactly BAG_SLOTS entries in slot order, item -1 = empty slot
    bool moveinv(const char *name, int from, int to); // fixed slots (Dec 1, Ed's word): place on an empty slot, swap on a different item, stack-merge on the same item; false when invalid
    bool equipitem(const char *name, const char *itemid);  // validates slot; swaps occupied slot back to inv
    const char *equipdeny(); // reason for the last equipitem refusal ("" when it did not refuse on class grounds)
    bool unequipslot(const char *name, int slot);
    int equippeditem(const char *name, int slot);          // item index, or -1
    int weapondamage(const char *name);                    // equipped mainhand bonus (0 when none)
    int armorvalue(const char *name);                      // sum of equipped armor values
    int usestack(const char *name, const char *itemid);     // consumable: heal amount, -1 when unusable
    // --- crafting Phase 2: timed stat buffs (buff consumables) ---
    // Buffs are session-bound: they persist through death (death never
    // touches this table) but are cleared on logout/disconnect, and a
    // fresh login never inherits prior-session rows. Expiry is server
    // clock (Unix time), so map changes and battleground mode changes
    // never reset the timer. Different buff types stack; the same type
    // never stacks (re-use refreshes the remaining time).
    const int BUFF_DURATION_SEC = 3600; // approved default (1 hour); the server
                                        // passes its rpg_buff_duration_sec VAR per use
    int buffmagnitude(int tier); // tier 0..4 -> 2/3/5/7/10, clamped
    bool applybuff(const char *name, int attr, int magnitude, int durationsec); // set/refresh one buff type
    int buffbonus(const char *name, int attr); // active magnitude, 0 when none/expired
    // --- crafting Phase 3: persistent gear bonuses (armor only) ---
    // gearbonus() sums equipped armor pieces' gearstat bonuses for one
    // attribute AFTER class weighting (favored full, rest half rounded
    // down); 0 when nothing equipped or class unknown. effectiveattr()
    // is the single stacking rule: base (= level) + gear (weighted) +
    // timed buff (full). Server-authoritative; recomputed on every read,
    // so equip/unequip/level/buff changes need no invalidation.
    int gearbonus(const char *name, int attr);
    int effectiveattr(const char *name, int level, int attr);
    int maxmanafor(const char *name, int level); // stat_maxmana with gear+buff Wisdom
    bool buffactive(const char *name, int attr, int &magnitude, int &secondsleft);
    int buffprune(const char *name, int *expired, int maxexpired); // drop expired rows, return count + attrs
    void clearbuffs(const char *name); // logout: drop all rows + cache
    int bufflist(const char *name, int *attrs, int *mags, int *secsleft, int max); // active buffs (debug/display)
    const char *equippedvwep(const char *name);             // equipped weapon model path, or NULL
    const char *equippedattach(const char *name, int slot); // equipped armor attach path for a slot, or NULL
    void saveinv(const char *name);                        // write-through persistence of inv+equipment

    // --- loot drops v1 (milestone step 4): server-side ---
    // MMO phase 2 (Nov 27): loot ownership. owner is the character
    // name stamped at kill/drop time ("" = unowned, anyone may take
    // it). A name, not a clientnum: a reconnect gets a new clientnum,
    // but the character name is stable, and party membership is by
    // name too (see rpg_lootcanpick in server.cpp).
    struct lootdrop { int idx; int item; float x, y, z; int born; char owner[64]; };
    int spoilloot(int item, float x, float y, float z, const char *owner = NULL); // returns drop idx, -1 on bad item
    void setlootborn(int idx, int now);                   // stamp server time at spawn
    bool getlootdrops(lootdrop *out, int maxout, int &n);
    bool takeloot(int idx);                                 // remove (picked up / expired)
    void updateloot(int now, int *expired, int maxexpired, int &nexpired); // expire old drops
    const int LOOT_LIFETIME_MS = 120000;
    const float LOOT_PICKUP_DIST = 3.0f;

    // --- client presentation caches (milestone step 4) ---
    // Filled by the N_RPG_* handlers in the client; the rpg module is linked
    // into the client too, so the GUI/HUD read these. Never authoritative.
    void setvwep(int clientnum, const char *path);   // "" clears the override
    const char *vwepfor(int clientnum);               // NULL = use the model's default vwep
    void setarmor(int clientnum, int slot, const char *path); // "" clears the slot's attach
    const char *armorfor(int clientnum, int slot);    // NULL = no attach for that slot
    void setcape(int clientnum, const char *path); // "" clears the cape attach
    const char *capefor(int clientnum);    // NULL = no cape equipped
    void setoffhand(int clientnum, const char *path); // "" clears the off-hand attach
    const char *offhandfor(int clientnum); // NULL = no off-hand item equipped
    void setshoulder(int clientnum, const char *path); // "" clears the shoulder attach
    const char *shoulderfor(int clientnum); // NULL = no shoulder item equipped
    void setclientoffhand(const char *path); // local sheet cache: mirror an off-hand attach path into clequip (Note 119)
    void clearpresentation(); // world entry: drop all stale vwep/armor/cape cache entries
    bool vwep_has_pvpglow(const char *path);          // client: true when the vwep path is a PvP weapon (data/rpg/pvpglow.cfg)
    void setmana(int mana, int maxmana);
    bool getclientmana(int &mana, int &maxmana);
    void setcooldown(int ability, int waitms, int now);
    int cooldownleft(int ability, int now);           // ms remaining, 0 when ready
    void setinv(const char *invstr, const char *equipstr, int level, int xp); // fixed 48-slot wire: "id:count;..." x48 in slot order, ":0;" = empty slot / "slot:id;..."
    bool getclientinv(itemstack *out, int maxout, int &n, int equipped[SLOT_COUNT]);
    bool getclientstats(int &level, int &xp); // level/xp from the last N_RPG_INV
    // Client copper cache (from N_RPG_GOLD, never authoritative).
    void setclientcopper(int copper);
    int getclientcopper(); // total copper, 0 when unset
    void setclientembers(int embers);
    int getclientembers(); // total Embers, 0 when unset (Blasque shop display)
    void setclientxp(int xp); // TEST-ONLY: set client XP for HUD verification
    void setloot(int idx, int item, float x, float y, float z);
    void removeloot(int idx);
    void clearloot();
    bool getclientloot(lootdrop *out, int maxout, int &n);

    // --- RPG radar marker plumbing (milestone: radar v1) ---
    // Marker categories for the PvE radar. NPCs, the quest system, and
    // gathering nodes do NOT exist in the game yet: their marker sources are
    // wired here and return 0 today, and light up automatically once those
    // systems land (quest chain v1 is next in the queue). Hostile mobs are
    // enumerated live by the HUD from AI state. Never fake data for the
    // empty categories. Plain float triples (x,y,z); no engine symbols, so
    // the server link is unaffected.
    enum { RPG_MARK_NPC = 0, RPG_MARK_QUESTMOB = 1, RPG_MARK_HOSTILE = 2, RPG_MARK_GATHER = 3, RPG_MARK_N = 4 };
    int npcmarkers(float *out, int maxout);       // 0 today: no NPC system yet
    int questmobmarkers(float *out, int maxout); // 0 today: no quest system yet
    // Gathering (Dec 29): ACTIVE nodes only, from the client node-state
    // cache (N_RPG_GATHERNODE). Inactive/unsynced nodes never mark, so
    // the radar cannot point at a node that is rotated out.
    int gathermarkers(float *out, int maxout);

    // --- quest chain v1: NPC quest givers (data-driven since editor Phase 1) ---
    // NPCs are NOT entities: one per-map data file (data/rpg/npcs_<map>.cfg)
    // is loaded at map change on both client and server. The client renders
    // each NPC's model idling at its map position, the pick code tests the
    // same cylinders, the radar reads the same positions, and the server
    // range-checks talk requests against the same coordinates. A hardcoded
    // fallback table (in rpg.cpp) is used ONLY when the data file is missing.
    struct npcdef
    {
        char id[64];       // stable id ("maren") used by quest data
        char name[96];     // display name ("Elder Maren")
        char model[128];   // model path ("npcs/female_peasant_static")
        float x, y, z;     // feet position on the map
        float yaw;         // facing (degrees, engine yaw convention)
        char dialogue[64]; // root dialogue graph name ("maren_main"); "vendor_main" = vendor marker
        char type[32];     // "questgiver", "vendor", "ambient" (editor Phase 1; behaviour in Phase 2/3)
        // Weapon/shield swap (Dec 17, Ed): optional attach model paths
        // ("npcs/attachments/sword_01") rendered on the model's
        // tag_weapon / tag_offhand joints. "" = none (the default for
        // every NPC without ss_npc_weapon / ss_npc_shield cfg lines).
        char weapon[128];
        char shield[128];
        // Town patrol (Dec 16, Ed): optional waypoint loop. npatrol >= 2
        // makes the NPC walk the loop server-side (position replicated
        // via N_RPG_NPCPOS, pause while talked to, resume after).
        // Points are feet positions; the first point is the start/home.
        // Dec 17: dense navmesh-following loops (Edmund: 74 points every
        // ~30-40u so straight segments stay on roads/ground instead of
        // cutting corners through walls and floating over dips), so the
        // cap is 128 and each point carries its own pause: dense points
        // pause 0, main stops pause patrolpause-length. patrolpauses[i]
        // < 0 means "use patrolpause" (old 3-arg ss_npc_patrol lines).
        enum { MAXPATROL = 128 };
        float patrol[MAXPATROL][3];
        float patrolpauses[MAXPATROL]; // per-point pause seconds, <0 = patrolpause
        int npatrol;
        float patrolspeed; // units/sec (0 = default 32)
        float patrolpause; // default seconds standing at a point (0 = none)
    };
    // Live (patrol) position: server tick writes it, clients receive it
    // via N_RPG_NPCPOS and interpolate. npcpos returns the live feet
    // position when valid, else the cfg position. Static NPCs never
    // get a live entry, so every existing caller is unchanged.
    void npcsetlive(int i, float x, float y, float z, float yaw, bool moving, bool immediate);
    void npcclearlive();
    bool npcpos(int i, float &x, float &y, float &z, float &yaw, bool &moving);
    // Solid NPC bodies (Dec 17, Ed): push a player circle (centre px,py,
    // feet/head z, radius pradius) out of every NPC body cylinder at its
    // live (patrol) position. The notice board is excluded: it is
    // wall-mounted, its z is its centre, and talk range must reach the
    // wall. Returns true with the pushed centre in outx/outy on overlap;
    // outx/outy are px/py otherwise. Client-side only (no protocol
    // change); talk range (16u) still reaches past the minimum centre
    // distance (pradius + NPC body radius).
    bool npccollidepush(float px, float py, float pfeet, float phead, float pradius, float &outx, float &outy);
    int npccount();
    const npcdef *npcat(int i); // NULL when out of range
    int npcindexbyid(const char *id); // -1 when unknown
    // Editor Phase 1: load NPCs for a map from data/rpg/npcs_<map>.cfg.
    // Falls back to the hardcoded table when the file is missing or invalid.
    // Returns true when the data file was loaded, false on fallback.
    // Called by the game layer at map change (client changemapserv, server changemap).
    bool loadnpcs(const char *mapname);
    // The map name the NPC table was last loaded for ("" when never loaded).
    const char *npcs_loaded_map();
    // True when the current NPC table came from a data file (not fallback).
    bool npcs_from_file();
    // Editor Phase 1: write the current NPC table back to data/rpg/npcs_<map>.cfg
    // in ss_* syntax. Returns false on write failure. Does not touch the fallback.
    bool savenpcs(const char *mapname);
    // Editor Phase 1 mutations (in-memory only until savenpcs). Returns the new
    // index on add, or -1 when the table is full / id already exists.
    int npc_add(const char *id, const char *name, const char *model, float x, float y, float z, float yaw, const char *dialogue, const char *type);
    // Move/rotate an NPC in memory. Returns false when idx is out of range.
    bool npc_move(int idx, float x, float y, float z, float yaw);
    // Remove an NPC in memory (shifts later entries down). Returns false when idx is out of range.
    bool npc_remove(int idx);
    // Editor Phase 2 (Dec 3, 2026): set an NPC's type / dialogue in
    // memory (until savenpcs). npc_set_type only accepts the three
    // known kinds ("questgiver", "vendor", "ambient") and returns false
    // otherwise; npc_set_dialogue stores any graph name but warns when
    // no such graph is loaded. Both return false when idx is out of range.
    bool npc_set_type(int idx, const char *type);
    bool npc_set_dialogue(int idx, const char *dialogue);
    // Maximum NPCs per map (static storage, so npcat pointers stay stable).
    enum { MAXNPCS = 64 };

    // --- ambient monster spawns (world map): static spawn-point table ---
    // Each row is one spawn point. Adding monster types later is a DATA
    // change: put the type key in `type`; the server resolves it to a
    // monster type id ("zombie" = random zombie today; bestiary keys will
    // resolve in the same place when those types land in monster.cpp).
    // Content lives in data/rpg/spawns_<map>.cfg, loaded by loadspawns()
    // at map load (same pattern as loadnpcs/loadquests); the hardcoded
    // FALLBACK_SPAWNS[] in rpg.cpp is used when the file is missing or
    // unparsable on rpg_01. type/area are fixed arrays (not pointers) so
    // a cfg-loaded row owns its strings and spawnpoint() stays stable.
    enum { MAXSPAWNS = 32 };
    struct spawndef
    {
        char type[32];   // monster set key, e.g. "zombie"
        float x, y, z;   // feet position on the map (spawner nudges +2)
        char area[64];   // human label for logs/docs, e.g. "south fields"
    };
    int spawnpointcount();
    const spawndef *spawnpoint(int i); // NULL when out of range
    bool loadspawns(const char *mapname);
    // Editor (Dec 3, 2026): move a spawn point in memory + write the
    // spawns file back (mirrors npc_move / savenpcs). Used by the 3D
    // gizmo when a mob spawn is the gizmo target; persist with spawn_save.
    bool spawn_move(int idx, float x, float y, float z);
    bool savespawns(const char *mapname);

    // --- quest engine v2 (data-driven): quest + dialogue definitions ---
    // Quests, their staged objectives, and NPC dialogue node graphs are
    // CONTENT: data/rpg/quests.cfg, parsed once at init on both client and
    // server (same ss_* setter syntax as the item content files). Stages are
    // plain integers per quest; stage 0 = never started, `finalstage` is the
    // terminal stage. Dialogue is server-authoritative: the server picks the
    // node, sends node text + response buttons; the client sends back only a
    // button index. Conditions/actions are the CLOSED vocabularies below -
    // dialogue data can never execute arbitrary script.
    // Battleground objectives (Call to Arms, Nov 1): BGKILL counts enemy
    // combatants felled in battlegrounds (game time only, killer only);
    // BGWIN counts battleground wins (objarg "any" = any mode, else a mode
    // key such as "ctf"); BGWINALL counts DISTINCT modes won (objcount =
    // modes required). BGKILL/BGWIN progress reuses the rpg_quests.kills
    // column (semantically "stage progress" for kill-like objectives, NOT
    // a monster-kill count) so no schema change is needed; BGWINALL
    // progress lives in rpg_bgmodewins rows (see bgrecordmodewin).
    // QOBJ_GATHER (Dec 29, mining): gather <itemid> <count> — progress
    // counts items actually yielded by gathering (questongather), reusing
    // the kills counter like the other count objectives. It is NOT a
    // fetch: buying/trading the item does not advance it, and the item
    // stays in the bag (turn-in dialogue may takeitem it if designed so).
    enum { QOBJ_NONE = 0, QOBJ_KILL, QOBJ_FETCH, QOBJ_TALK,
           QOBJ_BGKILL, QOBJ_BGWIN, QOBJ_BGWINALL, QOBJ_COLLECT, QOBJ_GATHER };
    // One objective of a stage (Dec 29 WoW-style audit): a stage may
    // carry several objectives (kill X and collect Y); objready needs
    // every one. At most one counter objective (kill/bgkill/bgwin/
    // bgwinall/gather) per stage, because progress persists in the single
    // rpg_quests.kills counter; collect/fetch progress is derived
    // from the bag, talk is its own turn-in. Validation enforces it.
    struct questobjective
    {
        int objtype;          // QOBJ_*
        char objarg[64];      // kill: monster class; collect/gather: item id;
                              // fetch: unused (roll); talk: npc id;
                              // bgwin: mode key ("any" or "ctf"/"koth"/"tff")
        int objcount;
    };
    struct queststage
    {
        int stage;            // stage number (>= 1)
        std::vector<questobjective> objectives;
        char journal[256];    // journal line for this stage
    };
    struct questdef
    {
        questdef() : qid(0), giver(-1), finalstage(0), repeatsec(0), poolmin(0), poolmax(0),
                     level(1), rewardxp(0), rewardcopper(0), rewarditemcount(0)
        { key[0] = name[0] = donetext[0] = rewarditem[0] = 0; }
        int qid;              // permanent append-only id (1..3 Maren, 4 relay, 5 errand, 6 fetch, 9..11 Call to Arms)
        char key[64];         // "cull_the_imps"
        char name[96];        // "Cull the Imps"
        int giver;            // npc index (resolved from ss_quest_giver id)
        int finalstage;       // terminal stage value
        int repeatsec;        // >0: repeatable template (fetch), cooldown seconds after turn-in
        char donetext[256];   // journal line on completion
        // Dec 29 (Ed: no quest limit, set up a good system): every
        // quest/dialogue collection is a dynamic vector; counts are
        // always derived from size(), never a parallel field that can
        // desync, and no content count is capped anywhere in the chain
        // (parse -> validate -> sync -> dialogue wire -> journal).
        // Structured metadata (Dec 29 audit, WoW quest_template
        // shape): level = quest level shown in the journal and the
        // minimum character level to accept; requires = prerequisite
        // quest ids that must be completed (chains); reward* = the
        // turn-in reward shown before accepting. Dialogue actions
        // still grant the reward (choice rewards stay dialogue);
        // validation cross-checks a declared reward against the
        // completing responses so the preview cannot lie.
        int level;
        std::vector<int> requires;
        int rewardxp, rewardcopper;
        char rewarditem[64];
        int rewarditemcount;
        std::vector<queststage> stages;
        std::vector<std::array<char, 64> > pool; // fetch pool item ids
        int poolmin, poolmax; // roll amount range
    };
    // Dialogue condition/action vocabularies (closed - add to the enum AND
    // the server executor; never arbitrary script).
    enum { CND_STAGE = 0, CND_HASITEM, CND_LEVEL, CND_QUESTDONE, CND_OBJREADY, CND_COOLDOWNREADY, CND_RECIPES };
    enum { CMP_EQ = 0, CMP_GE, CMP_LE, CMP_LT, CMP_GT };
    struct dlgcond
    {
        int verb;             // CND_*
        int qid;
        int op;               // CMP_* (stage/hasitem/level)
        int n;
        char item[64];        // hasitem
    };
    enum { ACT_SETSTAGE = 0, ACT_COMPLETEQUEST, ACT_GIVEITEM, ACT_TAKEITEM,
           ACT_GIVEXP, ACT_GIVEFETCHXP, ACT_SPAWNCHAMPION, ACT_ROLLFETCH,
           ACT_GIVEMONEY, ACT_BGQUEUE };
    struct dlgaction
    {
        int verb;             // ACT_*
        int qid;
        int n;                // setstage stage / givexp amount / givemoney copper
        char item[64];        // giveitem/takeitem ("rolled" = the fetch roll)
        int count;
    };
    struct dlgresponse
    {
        dlgresponse() : close(false) { text[0] = gotonode[0] = 0; }
        char text[160];
        std::vector<dlgcond> cond;
        std::vector<dlgaction> act;
        char gotonode[64];    // empty = none
        bool close;
    };
    struct dlgnode
    {
        dlgnode() : quest(0) { id[0] = 0; }
        char id[64];
        int quest;            // qid for $var substitution (0 = none)
        std::vector<dlgcond> when;
        std::vector<std::string> say;
        std::vector<dlgresponse> resp;
    };
    struct dlggraph
    {
        dlggraph() { name[0] = 0; }
        char name[64];
        std::vector<dlgnode> nodes;
    };
    // Content API (both sides). loadquests() runs after NPCs load at map
    // change, retried until success; defs are read-only afterwards.
    // Returns false when data/rpg/quests.cfg failed validation
    // (the server logs the reason and keeps running with no quest content).
    bool loadquests();
    int questdefcount();
    const questdef *questdefbyid(int qid);      // NULL when unknown
    const questdef *questdefbyindex(int i);     // 0..count-1
    const dlggraph *questgraph(const char *name); // NULL when unknown
    const queststage *queststageof(const questdef *qd, int stage); // NULL when no such stage
    bool validquest(int qid); // true when a quest def exists for qid
    // Entry node selection: first node (definition order) whose when-clauses
    // all hold; no-when nodes only match at entry when they are the graph's
    // last node (the fallback). Goto-only nodes never match at entry.
    // Returns the node index, or -1 when the graph is empty (never when valid).
    int dlgnode_selectentry(const dlggraph *g, const char *name);
    // $var substitution for node text: $progress/$target (kill), $amount/$item
    // (fetch), $name. Server-side (needs the character's repeatable row).
    void questtextsubst(const char *name, int qid, const char *in, char *out, int outlen);

    // --- quest engine v2: server-side per-character state (persisted in rpg.db) ---
    // Stages are integers: 0 = never started (no row yet), 1..N in progress,
    // finalstage = done. questsetstage upserts and resets progress; write-through.
    int queststate(const char *name, int qid);          // stage, 0 when never started
    int questkills(const char *name, int qid);          // progress counter for kill-like stages
    void questsetstage(const char *name, int qid, int stage);
    void questaddprogress(const char *name, int qid, int n = 1); // kill-like stages (KILL/BGKILL/BGWIN)
    bool questiscomplete(const char *name, int qid);    // stage == finalstage
    // Objective bookkeeping for sync/display. have/need: kill/bgkill -> kills/count;
    // bgwin -> wins/1; bgwinmodes -> distinct modes won/modes required;
    // fetch -> min(have,amount)/amount; talk/none -> 0/0.
    void questprogress(const char *name, int qid, int &have, int &need);
    // --- quest pools (Dec 11, quest-system checklist): available /
    // active / completed as a query, derived from quest state +
    // dialogue conditions, server-side where the authority lives.
    // A quest is AVAILABLE when stage is 0 and some dialogue response
    // would accept it right now: a response whose actions setstage it
    // above 0, with that node's when-clauses and the response's own
    // conditions all met for this character (level gates, questdone
    // chains, repeatable cooldowns all fall out of the dialogue data).
    // Reachability/entry shadowing is NOT modelled: if the offer
    // response exists and its conditions hold, the quest counts as
    // takeable, which is the semantics ! markers and a quest board
    // want. ACTIVE is 0 < stage < finalstage, COMPLETED is
    // stage == finalstage, NONE is everything else (unknown quest,
    // or stage 0 but not currently offerable, e.g. repeatable on
    // cooldown or a chain prerequisite unmet). The pool rides the
    // N_RPG_QUEST sync so the client cache can answer marker/board
    // queries without evaluating conditions itself.
    enum { QUESTPOOL_NONE = 0, QUESTPOOL_AVAILABLE, QUESTPOOL_ACTIVE,
           QUESTPOOL_COMPLETED, QUESTPOOL_LOCKED }; // LOCKED: offer exists, level/prereq unmet (grey !)
    struct questpoolentry
    {
        int qid, pool, stage, have, need, giver; // giver = npc index
    };
    bool questavailable(const char *name, int qid);
    // Structured gates only (level + prerequisite quests + repeatable
    // cooldown + not active/completed): the sharing eligibility test.
    bool questeligible(const char *name, int qid);
    // Every objective of the current stage met (server authority).
    bool questobjready(const char *name, int qid);
    // Dialogue-action reward audit helper: true when some completing
    // response grants at least the declared xp/copper/item.
    bool questrewarddeclared(const questdef *qd);
    // Atomic dialogue turn-in: wrap one response's actions so a crash
    // or a failed action cannot half-grant a reward.
    void dbtxn_begin(); void dbtxn_commit(); void dbtxn_rollback();
    int questpoolof(const char *name, int qid); // QUESTPOOL_*
    // Fill up to max entries of one pool, quest-definition order.
    // Returns how many were filled.
    int questpool(const char *name, int pool, questpoolentry *out, int max);
    // Abandon an active quest (Dec 11): stage/progress reset to 0 so
    // the quest is offerable again. Completed and never-started
    // quests refuse (false). Unlike a repeatable turn-in this does
    // NOT stamp the repeatable cooldown, and the rolled fetch item
    // is kept, so abandon + re-accept cannot re-roll for a better
    // fetch (repeatableroll keeps an un-turned-in roll). Quest items
    // already granted stay in the bag. BGWINALL mode rows clear,
    // same as a stage-0 reset.
    bool questabandon(const char *name, int qid);
    // Battleground mode wins (Call to Arms quest 9): one row per (character,
    // mode) won while the quest is active. INSERT OR IGNORE (a repeat win in
    // the same mode adds nothing). Rows are cleared when the quest's stage
    // is set to 0 (turn-in consumption), so a repeated quest starts clean.
    // Direct SQL (a character holds at most a few mode rows; no cache lifecycle).
    void bgrecordmodewin(const char *name, const char *mode);
    int bgmodewincount(const char *name);
    void bgclearmodewins(const char *name);
    // Server-evaluated condition (needs character state). Client never evaluates.
    bool dlgcondmet(const char *name, const dlgcond &c);
    // Called from the server kill path for every monster kill by a player.
    // Counts the kill toward EVERY active quest whose current stage has a
    // matching kill objective ("any" matches any monster; "champion" only the
    // tracked champion clientnum; otherwise the victim's class name). Party
    // credit is preserved: the caller loops party members. Appends counted
    // qids to `counted` (up to maxcounted) and returns how many counted.
    // Server stability step 2 (Nov 28): targetgeneration binds the
    // "champion" match to the tracked champion's incarnation (-1 skips
    // the generation check; callers pass the victim's botgeneration).
    int questonkill(const char *name, const char *victimclass, int targetclientnum,
                    bool ismonster, int *counted, int maxcounted, int targetgeneration = -1);
    // Called from the server battleground paths (NOT questonkill, which is
    // monster-gated and RPG-map-scoped). questonbgkill counts one enemy
    // combatant toward EVERY active BGKILL quest. questonbgwin counts a win
    // toward EVERY active BGWIN quest whose objarg is "any" or the won mode,
    // and records the mode toward EVERY active BGWINALL quest (only when the
    // mode is new for that character). Both append counted qids (up to
    // maxcounted) and return how many counted. Killer/winner only: NO party
    // sharing (mirrors the Embers grants, which pay the killer/winner only);
    // the caller gates on game time, human actor, and enemy/winning-team.
    int questonbgkill(const char *name, int *counted, int maxcounted);
    int questonbgwin(const char *name, const char *mode, int *counted, int maxcounted);
    // Called from the server gathering yield path for every item a swing
    // grants (main ore and bonuses alike). Counts toward EVERY active
    // quest whose current stage is gather <itemid> (exact item match),
    // by the granted count. Appends counted qids, returns how many.
    // The smith's first quest is gather copper_ore 5 (content lane).
    int questongather(const char *name, const char *itemid, int count, int *counted, int maxcounted);
    // --- gathering skills (Dec 29): additive table rpg_skills(name,
    // skill, xp); level derived via skilllevelforxp, never stored.
    // Direct SQL like recipes (a handful of rows per character).
    // skillxp returns stored XP (0 when no row / DB closed).
    // addskillxp adds and returns the new total (-1 on DB failure);
    // *leveledup (may be NULL) is set when the level rose.
    int skillxp(const char *name, int skill);
    int addskillxp(const char *name, int skill, int amount, bool *leveledup = NULL);
    // --- crafting recipes (Phase 1, Oct 27): per-character discovered
    // recipes, additive table rpg_recipes. One row per (character, recipe
    // key); the key is the canonical ingredient key from crafting.h, so a
    // recipe discovered in either slot order is one row. Server-side only;
    // the client displays the server's formatted lines, never its own rows.
    bool recipediscovered(const char *name, const char *key);
    void discoverrecipe(const char *name, const char *key);
    // Discovered keys in discovery order (rowid order). Returns count filled.
    int recipelist(const char *name, char keys[][256], int maxkeys);
    // One row per (character, quest): the rolled item/amount and the earliest
    // re-accept time. Server-side only.
    bool repeatableready(const char *name, int qid); // cooldown elapsed (or never rolled)
    bool repeatableroll(const char *name, int qid);  // roll item+amount from the pool
    bool repeatableget(const char *name, int qid, char *item, int itemlen, int *amount);
    void repeatablesetcooldown(const char *name, int qid); // readyat = now + repeatsec
    // --- party + safety v1 (Oct 19): per-player mute/block lists, persisted ---
    // in rpg.db (additive tables rpg_mutes / rpg_blocks). Used server-side.
    bool ismuted(const char *owner, const char *target);
    bool togglemute(const char *owner, const char *target); // returns true when now muted
    bool isblocked(const char *owner, const char *target);
    bool toggleblock(const char *owner, const char *target); // returns true when now blocked
    // --- clan system v1 (Oct 19): persisted in rpg.db, server-validated ---
    // ranks: 0 = Leader, 1 = Officer, 2 = Member
    enum { CLAN_RANK_LEADER = 0, CLAN_RANK_OFFICER = 1, CLAN_RANK_MEMBER = 2 };
    int clan_create(const char *name, const char *tag, const char *leader); // returns id, -1 if name taken
    int clan_of(const char *name); // clan id, 0 if none
    int clan_rank(const char *name); // rank, -1 if none
    bool clan_info(int id, char *name, char *tag, char *leader); // true if found
    bool clan_addmember(int id, const char *name, int rank);
    void clan_removemember(const char *name);
    bool clan_setrank(const char *name, int rank);
    void clan_disband(int id);
    int clan_membercount(int id);
    void clan_tagof(const char *name, char *tag); // empty if none
    int clan_memberlist(int id, char names[][64], int *ranks, int max); // returns count
    // --- social window v1 (.148, Nov 25): ranks, notes, MOTD, log, friends ---
    // Privilege bits, stored per rank in rpg_clan_ranks (see below). Rank 0
    // (Leader) always has every privilege, whatever the stored flags say.
    enum {
        CLAN_PRIV_INVITE = 1<<0,  // invite to the clan
        CLAN_PRIV_KICK = 1<<1,    // kick members below own rank
        CLAN_PRIV_PROMOTE = 1<<2, // promote/demote, up to 1 rank below own
        CLAN_PRIV_MOTD = 1<<3,    // set the message of the day
        CLAN_PRIV_NOTE = 1<<4,    // edit public member notes
        CLAN_PRIV_ONOTE = 1<<5,   // view/modify officer notes
        CLAN_PRIV_INFO = 1<<6,    // modify clan information
        CLAN_PRIV_CONTROL = 1<<7, // edit ranks + privileges
        CLAN_PRIV_CHAT = 1<<8,    // speak in clan chat (listening is universal)
        CLAN_PRIV_ALL = 0x1FF
    };
    int clan_priv_default(int rank); // default privs for a fresh rank index
    bool clan_haspriv(const char *name, int priv); // leader always true
    // Rank store (rpg_clan_ranks, seeded lazily with 3 defaults per clan).
    void clan_ranks_ensure(int id);
    int clan_rankcount(int id);
    bool clan_rankname(int id, int rank, char *buf, int buflen);
    int clan_rankprivs(int id, int rank);
    bool clan_setrankname(int id, int rank, const char *name);
    bool clan_setrankpriv(int id, int rank, int priv, bool on);
    bool clan_rankadd(int id, const char *name); // appends a new lowest rank (max 8)
    bool clan_rankdel(int id); // removes the lowest rank; false when members hold it or only 2 ranks left
    // Member notes (31 chars each; officer note visible to officers+ only).
    bool clan_setnote(const char *name, const char *note, bool officer);
    bool clan_getnotes(const char *name, char *note, int notelen, char *onote, int onotelen);
    // Message of the day + clan information (rpg_clans columns).
    bool clan_setmotd(int id, const char *motd);
    bool clan_getmotd(int id, char *buf, int buflen);
    bool clan_setinfo(int id, const char *info);
    bool clan_getinfo(int id, char *buf, int buflen);
    // Action log (rpg_clan_log): joins, leaves, kicks, promotes, demotes,
    // rank changes, disbands. Lines are "ts\x1factor\x1faction\x1ftarget",
    // newest first.
    void clan_log(int id, const char *actor, const char *action, const char *target);
    int clan_loglist(int id, char lines[][256], int max);
    // Canonical character name for a typed name (case-insensitive,
    // characters table); false when no such character exists. Dec 15:
    // friend/clan commands resolve through this so a mistyped case
    // cannot create a dead "never online" entry.
    bool resolvecharname(const char *name, char *out, int outlen);
    // Friends (rpg_friends): callers resolve the target first.
    bool friend_add(const char *owner, const char *target);
    bool friend_remove(const char *owner, const char *target);
    bool friend_is(const char *owner, const char *target);
    int friend_list(const char *owner, char names[][64], int max);
    // Character lookup for roster/who rows (level, class, last map, last seen).
    bool charinfo(const char *name, int *level, char *archetype, int alen, char *map, int mlen, int *lastseen);
    bool charisbot(const char *name); // characters.bot flag (Who list skips bots)
    // Ignore lists (rpg_mutes / rpg_blocks), same shape as friend_list.
    int mutelist(const char *owner, char names[][64], int max);
    int blocklist(const char *owner, char names[][64], int max);
    // "5m ago" / "2h ago" / "3d ago" / "never" for a unix timestamp (0 = now).
    void fmt_timeago(int ts, char *buf, int buflen);
    // --- social window v1 (.148): client-side cache (never authoritative) ---
    // Filled by N_RPG_SOCSYNC; the GUI reads it through the accessors below.
    void rpg_social_sync(int kind, const char *payload);
    int rpg_social_tab(); void rpg_social_settab(int tab); // 0 Friends, 1 Clan, 2 Who
    bool rpg_social_inclan(); // client clan cache OR synced roster header
    // Clan-create result (SOC_CLANRESULT push): last outcome message
    // for the clan window; ok 1 = founded, 0 = rejected ("" = none yet).
    void rpg_social_clanresult(char *buf, int buflen, int *ok);
    int rpg_social_mode(); void rpg_social_setmode(int mode); // 0 Player Status, 1 Guild Status
    bool rpg_social_showoff(); void rpg_social_setshowoff(bool on);
    bool rpg_social_control(); void rpg_social_setcontrol(bool on);
    bool rpg_social_info(); void rpg_social_setinfo(bool on);
    int rpg_social_sel(); void rpg_social_setsel(int idx); // -1 = none
    int rpg_social_rank_sel(); void rpg_social_setrank_sel(int idx); // -1 = none
    int rpg_social_rows(int tab); // visible rows (clan list honours show-offline)
    void rpg_social_cell(int tab, int row, int col, char *buf, int buflen);
    // One pre-formatted list row (name padded, class-coloured) + header line.
    void rpg_social_row(int tab, int row, char *buf, int buflen);
    void rpg_social_rowheader(int tab, char *buf, int buflen);
    void rpg_social_claninfo(char *name, int nlen, char *tag, int tlen, char *leader, int llen, char *motd, int mlen, char *info, int ilen, int *count, int *online, int *myprivs);
    int rpg_social_rankrows();
    void rpg_social_rankcell(int row, int col, char *buf, int buflen);
    int rpg_social_rankprivs_sel(); // stored privs of the selected rank
    int rpg_social_logrows();
    void rpg_social_logline(int i, char *buf, int buflen);
    int rpg_social_ignorerows(); // "name\x1fkind" rows (muted/blocked)
    void rpg_social_ignorecell(int row, int col, char *buf, int buflen);
    // Selected-row details (tab 0/1/2): name, rank index, rank name, online,
    // level, class, zone, last-seen text, public note, officer note.
    void rpg_social_selinfo(char *name, int nlen, int *rank, char *rankname, int rnlen, int *online, int *level, char *cls, int clen, char *zone, int zlen, char *lastseen, int llen, char *note, int notelen, char *onote, int olen);
    bool rpg_social_can(int priv); // my stored privs (leader = all)
    void rpg_social_dump(); // conoutf cache summary (harness)
    // --- clan system v1: client presentation cache (never authoritative) ---
    void setclientclan(int id, int rank, const char *name, const char *tag);
    bool getclientclan(int &id, int &rank, char *name, char *tag); // true when in a clan
    // --- character select (ITEM 5): client-side direct rpg.db access ---
    // Lists up to max characters (name, level, archetype, model). Returns count.
    // Opens its own SQLite handle; safe to call from the main menu.
    // This is the LOCAL (solo/offline) list: every non-bot character in
    // the local DB. When the client is connected to a server the list
    // comes from the server instead (charlist_owner via N_RPG_CHARLIST),
    // so the server's registry is the authority there.
    int charlist(char names[][64], int *levels, char archetypes[][32], char models[][64], int max);
    int charlist_details(char names[][64], int *levels, int *xps, int *coppers, int *embers, char archetypes[][32], char models[][64], char hotbars[][128], int max);
    bool charexists(const char *name); // true if a character row with this name exists
    bool chararchetype(const char *name, char *out, int max); // archetype for one character ("" if unknown)
    bool charmodel(const char *name, char *out, int max); // model dir for one character ("" if unknown)
    // Outfit appearance swap (Nov 10, Warrior equip test): apply or remove an
    // outfit suffix on a character's model dir. suffix like "_ranger" applies
    // it (base + suffix); NULL reverts to the base model. The base is the
    // current appearance with any known outfit suffix stripped, so outfits
    // swap cleanly and unequip reverts. Writes the new model dir to outmodel
    // and updates the DB; returns false when the character/model is unknown.
    bool applyoutfit(const char *name, const char *suffix, char *outmodel, int maxout);
    bool charcreate(const char *name, const char *archetype, const char *model); // local create: false if name taken or 3+ chars in the local DB
    // Mirror a server-listed character's archetype/appearance into the
    // local DB (Dec 18 2026): upsert touching ONLY those two columns,
    // bypassing charcreate's 3-row cap (stale local rows must not block
    // the mirror; the account list is the authority). A character
    // created on another install then resolves classforname locally,
    // so the class-filtered shops work. Empty values never clobber a
    // stored one. False on bad name / DB failure (caller logs).
    bool charmirror(const char *name, const char *archetype, const char *model);
    bool chardelete(const char *name); // local delete (solo/offline path; server deletes go through chardelete_owner)
    // Champion tracking (server-side session state; the champion is a real
    // monster client spawned by the quest system, not a test spawn).
    // Server stability step 2 (Nov 28): the champion binds by (clientnum,
    // generation), same shape as the ambient fix — a recycled bot slot can
    // no longer inherit the champion's engagement, leash or quest credit.
    void setchampioncn(int cn, int gen);
    int championcn();          // -1 when none tracked
    int championgen();         // botgeneration of the tracked champion
    void clearchampioncn();

    // --- mouse & targeting v1 (milestone step 6): client presentation state ---
    // Plain data only (no engine symbols) so the server link is unaffected.
    // Selection + auto-attack are client intent; the server re-validates every
    // cast exactly as before. NPC selection rides alongside monster selection
    // (quest chain v1): selecting one clears the other.
    enum { RPG_HOVER_DEFAULT = 0, RPG_HOVER_LOOT = 1, RPG_HOVER_HOSTILE = 2, RPG_HOVER_QUEST = 3, RPG_HOVER_TURNIN = 4 };
    void cursoraccum(int dx, int dy);              // add relative motion to the free cursor
    void cursorget(float &x, float &y);            // raw accumulated cursor pos (screen px)
    void cursorset(float x, float y);
    void cursorclamp(float &x, float &y, int w, int h);
    int  hoverstate(); void sethoverstate(int s);  // HOVER_* above
    int  selectedtarget(); void selecttarget(int clientnum); // -1 = none
    int  selectednpc(); void selectnpc(int idx);             // -1 = none (quest chain v1)
    bool autoattacking(); void setautoattack(bool on);
    void cleartargeting();                          // deselect + stop auto-attack (map change, death)

    // --- quest engine v2: client presentation caches (never authoritative) ---
    // Per-quest sync from the server (N_RPG_QUEST + N_RPG_QTEXT). Drives the
    // on-screen quest tracker, the radar's quest-mob highlight, and the J-key
    // quest log (a derived view - no new table).
    void setclientquest(int qid, int state, int kills, int need, int pool);
    void setclientquesttext(int qid, const char *text); // objective display text
    // Bundle (Oct 28): HUD buff display, client presentation cache (never
    // authoritative). One entry per active buff type the server has told
    // us about (attr -> server-clock expiry + magnitude). The server syncs
    // on use, expiry, and every map change; buffs clear server-side on logout.
    // v0.1.37: magnitude rides the sync so the buff-row hover tooltip can
    // show "+N Strength" (tier backgrounds stay inventory-only).
    void setclientbuff(int attr, int expires, int mag);
    void clearclientbuffs();
    int clientbufflist(int *attrs, int *exps, int *mags, int max); // active, expiry-pruned, attr order
    bool getclientquest(int &qid, int &state, int &kills, int &need); // tracked quest
    int getclientquests(int *qids, int *states, int *kills, int *needs, int max); // up to max in-progress quests, lowest-id first (multi-quest tracker)
    bool getclientquesttext(int qid, char *buf, int buflen);
    int clientqueststate(int qid); // -1 when the client has no row for qid
    int clientquestpool(int qid);  // QUESTPOOL_* from the last sync, NONE when unknown
    // True when a monster with this display name is a current quest target.
    bool isquestmobtarget(const char *monname);
    // --- radar combat tracking (Oct 21): client-side "in combat with" set ---
    // The client learns about combat from N_DAMAGE (player damages a mob, or
    // a mob damages the player). A mob counts as in combat with the player
    // while damage was exchanged within REGEN_DELAY_MS (the game's own
    // out-of-combat window). The radar uses this for its aggro override: a
    // mob marker is drawn when the mob is an active quest objective OR in
    // combat with the player - never hide something that is attacking you.
    void notecombatsignal(int clientnum); // record a damage exchange with this mob
    bool incombatwith(int clientnum);     // damage exchanged within REGEN_DELAY_MS
    void rpg_buildjournal(); // rebuild the J-key log from the quest caches
    int rpg_journal_lines();
    void rpg_journal_line(int i, char *buf, int buflen);
    // Active quests as structured rows (journal Abandon buttons):
    // recorded by rpg_buildjournal, definition order.
    int rpg_journal_active();          // count
    int rpg_journal_active_qid(int i); // qid, -1 out of range
    // Structured journal rows (Dec 11 Lua journal): recorded by
    // rpg_buildjournal, ordered Active, Available, Completed (pool
    // from the server sync; definition order inside each pool).
    struct journalrow
    {
        int qid, pool, stage, have, need, level; // pool = QUESTPOOL_*
        char name[96];
        char giver[96];   // quest giver display name, "" when unknown
        char detail[320]; // stage journal / donetext / speak-with line
    };
    int rpg_journal_rows();                    // count
    const journalrow *rpg_journal_row(int i);  // NULL out of range
}
