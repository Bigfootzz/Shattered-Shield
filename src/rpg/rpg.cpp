// Shattered Shield RPG persistence (milestone steps 1+2)
// + ability session state (milestone step 3).
// SQLite-backed character store. Identity = player name for now.
#include "rpg.h"
#include "stats.h"
#include "abilities.h"
#include "items.h"
#include "events.h"
#include "sqlite3.h"
#include "cube.h"
#include "diaglog.h"

#ifdef _WIN32
extern "C" int rand_s(unsigned int *);
#endif
#include <ctime>
#include <map>
#include <set>
#include <string>
#include <vector>

// Load-path profiling flag (Oct 22, fix-list item 1); defined in
// fpsgame/client.cpp as VARP(rpg_loadprofile) inside namespace game.
// Client-only: the dedicated server has no rpg_loadprofile (and no SDL),
// so the profiling branches below are compiled out of the server build.
#ifdef CLIENT
namespace game { extern int rpg_loadprofile; }
#endif
// MMO phase 2 (Nov 27): the engine's challenge-response helper lives
// in ::server (server.cpp, declared in fpsgame/game.h). Declared here
// so the login check can use the exact same shape; callers pass every
// argument explicitly (no default maxlen on this declaration).
namespace server { extern void hashpassword(int cn, int sessionid, const char *pwd, char *result, int maxlen); }

namespace rpg
{
    static sqlite3 *db = NULL;
    static string dbfile;

    // --- data-driven level thresholds: cumulative XP to REACH each level ---
    static const int XP_TABLE[MAX_LEVEL + 1] =
    {
        /* 0 */ 0,
        /* 1 */ 0,
        /* 2 */ 100,
        /* 3 */ 250,
        /* 4 */ 500,
        /* 5 */ 900,
        /* 6 */ 1500,
        /* 7 */ 2300,
        /* 8 */ 3300,
        /* 9 */ 4600,
        /*10 */ 6200,
        /*11 */ 7950,
        /*12 */ 9900,
        /*13 */ 12050,
        /*14 */ 14400,
        /*15 */ 17000,
        /*16 */ 19850,
        /*17 */ 23000,
        /*18 */ 26450,
        /*19 */ 30250,
        /*20 */ 34450,
        /*21 */ 39050,
        /*22 */ 44100,
        /*23 */ 49650,
        /*24 */ 55750,
        /*25 */ 62450,
        /*26 */ 69800,
        /*27 */ 77900,
        /*28 */ 86800,
        /*29 */ 96600,
        /*30 */ 107400,
        /*31 */ 119300,
        /*32 */ 132400,
        /*33 */ 146800,
        /*34 */ 162650,
        /*35 */ 180100,
        /*36 */ 199300,
        /*37 */ 220400,
        /*38 */ 243600,
        /*39 */ 269100,
        /*40 */ 297150,
        /*41 */ 328000,
        /*42 */ 361950,
        /*43 */ 399300,
        /*44 */ 440400,
        /*45 */ 485600,
        /*46 */ 535300,
        /*47 */ 589950,
        /*48 */ 650050,
        /*49 */ 716150,
        /*50 */ 788850,
    };

    // in-memory view of currently connected characters (write-through to the DB)
    // level/xp persist; mana/cooldowns are session-only (milestone step 3).
    // inventory + equipment persist write-through (milestone step 4).
    struct cachedchar
    {
        int level;
        int xp;
        int copper; // total copper (100c = 1s, 100s = 1g)
        int embers; // PvP currency (Oct 31): spent at Blasque, never copper
        int mana;
        int lastcast[ABILITY_COUNT]; // millis of last successful cast per ability
        int lastregen;               // millis of last regen tick (<0 = not started)
        int lastcombatms = -1;       // server millis of last damage dealt/taken (<0 = never)
        std::map<int, int> inv;      // item index -> count (session view of rpg_inventory)
        int invslot[BAG_SLOTS];      // fixed bag slots 0..47: item index, or -1 = empty (Dec 1, Ed's word — gaps persist; drag places / swaps by slot)
        int equipped[SLOT_COUNT];    // item index per slot, -1 = empty (session view of rpg_equipment)
    };

    static void initinv(cachedchar &cc)
    {
        cc.inv.clear();
        loopi(BAG_SLOTS) cc.invslot[i] = -1;
        loopi(SLOT_COUNT) cc.equipped[i] = -1;
    }
    // Fixed bag slots (Dec 1, Ed's word): every item occupies a slot
    // 0..47; empty slots are real gaps that persist until something is
    // placed there. One cell per item id (inv is one entry per id, so a
    // second stack of the same item cannot exist — additem folds counts
    // into the single entry). These helpers are the only places that
    // touch invslot, so a mutation site that forgot the array can never
    // lose an item from the database; the live getinventory path
    // deliberately does NOT repair, so the headless tests catch a missed
    // site instead of masking it.
    static int invslotfind(const cachedchar &cc, int id)
    {
        loopi(BAG_SLOTS) if(cc.invslot[i] == id) return i;
        return -1;
    }
    static int invslotfirstfree(const cachedchar &cc)
    {
        loopi(BAG_SLOTS) if(cc.invslot[i] < 0) return i;
        return -1;
    }
    // Repair the slot array against the map: drop entries for items no
    // longer owned (or duplicated), then place owned items missing from
    // the array into the first free slots. Runs on load and before the
    // DB write. A bag holding more than 48 distinct items cannot place
    // the excess (additem refuses a 49th distinct item, so this only
    // fires on a corrupt or hand-edited database) — those stay owned in
    // the map and saveinv parks them (ord 1000+) rather than dropping
    // them, so a save never destroys an item.
    static void invslotfix(cachedchar &cc)
    {
        loopi(BAG_SLOTS)
        {
            int id = cc.invslot[i];
            if(id < 0) continue;
            if(cc.inv.find(id) == cc.inv.end()) { cc.invslot[i] = -1; continue; }
            bool dup = false;
            for(int j = 0; j < i; j++) if(cc.invslot[j] == id) { dup = true; break; }
            if(dup) cc.invslot[i] = -1;
        }
        for(std::map<int, int>::iterator it = cc.inv.begin(); it != cc.inv.end(); ++it)
        {
            if(invslotfind(cc, it->first) < 0)
            {
                int s = invslotfirstfree(cc);
                if(s >= 0) cc.invslot[s] = it->first;
            }
        }
    }
    static std::map<std::string, cachedchar> cache;
    // quest chain v1: session view of rpg_quests (defined/loaded below)
    struct qrow { int state; int kills; };
    static std::map<std::string, std::map<int, qrow> > questcache;
    static void questcacheload(const char *name);
    static void rpcacheload(const char *name);
    static bool saveinv_locked(const char *name); // defined with saveinv below; shares its body without re-entering the transaction
    // quest engine v2: repeatable fetch state, session view of rpg_repeatables
    struct rprow { char item[64]; int amount; int readyat; };
    static std::map<std::string, std::map<int, rprow> > rpcache;
    // Crafting Phase 2: buff cache (declared up top so shutdown() can clear it;
    // functions live with the other inventory code below).
    struct buffrow { int magnitude; int expires; };
    static std::map<std::string, std::map<int, buffrow> > buffcache;

    static cachedchar *findcached(const char *name)
    {
        if(!name || !name[0]) return NULL;
        std::map<std::string, cachedchar>::iterator it = cache.find(std::string(name));
        return it == cache.end() ? NULL : &it->second;
    }

    static void initcaststate(cachedchar &cc, int level, int now)
    {
        cc.mana = maxmana(level);
        loopi(ABILITY_COUNT) cc.lastcast[i] = -1000000000; // every ability ready on connect
        cc.lastregen = now;
        cc.lastcombatms = -1; // never fought: out of combat (mana/HP start full anyway)
    }

    static void loadinv(const char *name); // defined below onconnect

    int xpforlevel(int level)
    {
        if(level < 2 || level > MAX_LEVEL) return -1;
        return XP_TABLE[level];
    }

    const char *dbpath()
    {
        return dbfile;
    }

    bool connected()
    {
        return db != NULL;
    }
    static void acct_ensure_schema(sqlite3 *cdb); // accounts (protocol 280), defined with the account functions below

    static bool execsql(const char *sql)
    {
        char *err = NULL;
        int rc = sqlite3_exec(db, sql, NULL, NULL, &err);
        if(rc != SQLITE_OK)
        {
            conoutf(CON_ERROR, "rpg: sqlite error: %s", err ? err : sqlite3_errmsg(db));
            sqlite3_free(err);
            return false;
        }
        return true;
    }

    // SQLite hardening (Nov 28, Claude plan item 2a): write statements used
    // to call sqlite3_step unchecked, so a failed write (disk full, locked,
    // corrupt) vanished silently. stepdone() checks the return and logs the
    // failure with the statement's purpose, so persistence failures surface
    // in the server log instead of losing data quietly. Takes the handle so
    // the character-delete path (second handle) can use it too.
    static bool stepdone(sqlite3 *h, sqlite3_stmt *st, const char *what)
    {
        int rc = sqlite3_step(st);
        if(rc != SQLITE_DONE)
        {
            conoutf(CON_ERROR, "rpg: sqlite write failed (%s): %s", what, sqlite3_errmsg(h));
            return false;
        }
        return true;
    }

    // Schema version (Nov 28, Claude plan item 2b): numbered migrations.
    // Version 1 is the schema as of v0.1.151-test (accounts + recovery,
    // inventory, quests, clans, buffs, hotbar). A future schema change adds
    // a block in init() gated on this version (if(v < 2) { ...; set 2; }),
    // so old databases migrate instead of breaking.
    static int schemaversion()
    {
        sqlite3_stmt *st = NULL;
        int v = 0;
        if(sqlite3_prepare_v2(db, "SELECT version FROM schema_version LIMIT 1", -1, &st, NULL) == SQLITE_OK)
        {
            if(sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int(st, 0);
            sqlite3_finalize(st);
        }
        return v;
    }

    // Fixed bag slots (Dec 1, schema version 2): one-time migration
    // from the compact 1-based ord (step 4) to 0-based slot indices.
    // Per character, rows in old display order (ord, rowid) take slots
    // 0..n-1. A bag with more than 48 items keeps its first 48 in
    // slots and leaves the rest parked (ord untouched, >= 48):
    // loadinv skips them and saveinv never deletes them, so nothing is
    // lost — they are simply unreachable in the 48-slot bag until a
    // bag-expansion change surfaces them. Runs once, gated on
    // schemaversion() >= 2; the on-start backup (Nov 28) already copied
    // the database before this runs.
    static void migrateinvslots()
    {
        if(!db || schemaversion() >= 2) return;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "SELECT DISTINCT name FROM rpg_inventory", -1, &st, NULL) != SQLITE_OK) return;
        std::vector<std::string> names;
        while(sqlite3_step(st) == SQLITE_ROW)
        {
            const unsigned char *n = sqlite3_column_text(st, 0);
            if(n) names.push_back((const char *)n);
        }
        sqlite3_finalize(st);
        int parked = 0;
        for(size_t c = 0; c < names.size(); c++)
        {
            sqlite3_stmt *rs = NULL;
            if(sqlite3_prepare_v2(db, "SELECT rowid FROM rpg_inventory WHERE name=?1 ORDER BY ord, rowid", -1, &rs, NULL) != SQLITE_OK) continue;
            sqlite3_bind_text(rs, 1, names[c].c_str(), -1, SQLITE_TRANSIENT);
            int slot = 0;
            while(sqlite3_step(rs) == SQLITE_ROW)
            {
                sqlite3_int64 rowid = sqlite3_column_int64(rs, 0);
                if(slot < BAG_SLOTS)
                {
                    sqlite3_stmt *up = NULL;
                    if(sqlite3_prepare_v2(db, "UPDATE rpg_inventory SET ord=?1 WHERE rowid=?2", -1, &up, NULL) == SQLITE_OK)
                    {
                        sqlite3_bind_int(up, 1, slot);
                        sqlite3_bind_int64(up, 2, rowid);
                        sqlite3_step(up);
                        sqlite3_finalize(up);
                    }
                    slot++;
                }
                else parked++;
            }
            sqlite3_finalize(rs);
        }
        if(parked > 0) conoutf("rpg: inventory slot migration: %d item rows parked (>48 items in a bag)", parked);
        execsql("UPDATE schema_version SET version=2");
    }

    void init()
    {
        if(db) return;
        const char *p = findfile("rpg.db", "w"); // engine home dir, same convention as other server data
        copystring(dbfile, p ? p : "rpg.db");
        if(sqlite3_open(dbfile, &db) != SQLITE_OK)
        {
            conoutf(CON_ERROR, "rpg: could not open character database '%s': %s", (const char *)dbfile, sqlite3_errmsg(db));
            sqlite3_close(db);
            db = NULL;
            return;
        }
        // MMO hardening (Nov 27): WAL lets readers proceed while a
        // writer holds the DB, and a busy timeout keeps the second handle
        // used by character select/create/delete from failing a create on
        // SQLITE_BUSY when it races a tick write. journal_mode is a
        // persistent property of the file; the timeout is per handle.
        sqlite3_busy_timeout(db, 5000);
        execsql("PRAGMA journal_mode=WAL");
        // Startup integrity check (Nov 28, Claude plan item 2c): refuse to
        // run on a corrupt database. Same fail-closed shape as the open
        // failure above: log, close, db stays NULL and persistence is off.
        {
            sqlite3_stmt *st = NULL;
            bool ok = false;
            if(sqlite3_prepare_v2(db, "PRAGMA quick_check", -1, &st, NULL) == SQLITE_OK)
            {
                if(sqlite3_step(st) == SQLITE_ROW)
                {
                    const unsigned char *v = sqlite3_column_text(st, 0);
                    if(v && !strcmp((const char *)v, "ok")) ok = true;
                }
                sqlite3_finalize(st);
            }
            if(!ok)
            {
                conoutf(CON_ERROR, "rpg: character database '%s' failed integrity check, refusing to run", (const char *)dbfile);
                sqlite3_close(db);
                db = NULL;
                return;
            }
        }
        // On-start backup (Nov 28, Claude plan item 2d): one copy,
        // overwritten each start, so a bad migration or a corrupt write
        // never destroys the only copy. The backup API copies through
        // SQLite, so WAL content is included; best-effort, a failed
        // backup logs and the server still starts.
        {
            char bakfile[512];
            formatstring(bakfile)("%s.bak", (const char *)dbfile);
            sqlite3 *bdest = NULL;
            if(sqlite3_open(bakfile, &bdest) == SQLITE_OK)
            {
                sqlite3_backup *bk = sqlite3_backup_init(bdest, "main", db, "main");
                if(bk)
                {
                    if(sqlite3_backup_step(bk, -1) != SQLITE_DONE)
                        conoutf(CON_ERROR, "rpg: database backup failed: %s", sqlite3_errmsg(bdest));
                    sqlite3_backup_finish(bk);
                }
                else conoutf(CON_ERROR, "rpg: database backup failed to start: %s", sqlite3_errmsg(bdest));
                sqlite3_close(bdest);
            }
            else conoutf(CON_ERROR, "rpg: could not open backup database '%s': %s", bakfile, sqlite3_errmsg(bdest));
        }
        // Schema version (Nov 28, Claude plan item 2b): seed version 1 on
        // a fresh or pre-version database; migrations gate on schemaversion().
        execsql("CREATE TABLE IF NOT EXISTS schema_version(version INTEGER NOT NULL)");
        if(schemaversion() <= 0) execsql("INSERT INTO schema_version(version) VALUES(1)");
        execsql("CREATE TABLE IF NOT EXISTS characters("
                "name TEXT PRIMARY KEY,"
                "level INTEGER NOT NULL DEFAULT 1,"
                "xp INTEGER NOT NULL DEFAULT 0,"
                "copper INTEGER NOT NULL DEFAULT 0,"
                "embers INTEGER NOT NULL DEFAULT 0,"
                "map TEXT NOT NULL DEFAULT '',"
                "posx REAL NOT NULL DEFAULT 0, posy REAL NOT NULL DEFAULT 0, posz REAL NOT NULL DEFAULT 0,"
                "yaw REAL NOT NULL DEFAULT 0,"
                "archetype TEXT NOT NULL DEFAULT '',"
                "appearance TEXT NOT NULL DEFAULT '',"
                "created_at INTEGER NOT NULL DEFAULT 0,"
                "last_seen INTEGER NOT NULL DEFAULT 0,"
                "bot INTEGER NOT NULL DEFAULT 0)");
        // v0.1.23 migration: existing DBs lack the copper column. ALTER fails
        // harmlessly (logged once) when the column already exists (new DBs).
        { char *err = NULL; sqlite3_exec(db, "ALTER TABLE characters ADD COLUMN copper INTEGER NOT NULL DEFAULT 0", NULL, NULL, &err); sqlite3_free(err); }
        // PvP currency (Oct 31): same migration pattern for embers.
        { char *err = NULL; sqlite3_exec(db, "ALTER TABLE characters ADD COLUMN embers INTEGER NOT NULL DEFAULT 0", NULL, NULL, &err); sqlite3_free(err); }
        // Bot flag (Nov 13, v0.1.99 playtest: bots on the select screen):
        // battleground / world bots get real character rows, and the select
        // screen must never list them. A name-pool filter is not enough —
        // the bots-repo world bots (Wren/Kestrel/Lark) share this DB and
        // were not in the main game's pool, so they leaked through.
        // Same migration pattern: flags bot rows durably by data, not name.
        { char *err = NULL; sqlite3_exec(db, "ALTER TABLE characters ADD COLUMN bot INTEGER NOT NULL DEFAULT 0", NULL, NULL, &err); sqlite3_free(err); }
        // Action-bar assignment (Nov 27): per-character hotbar layout, CSV
        // of 10 ability ids (slot 1..10, -1 = unassigned). Same migration
        // pattern as copper/embers/bot: ALTER fails harmlessly when the
        // column already exists (new DBs) or the DB predates it; reads and
        // writes fail closed until the migration has run (server init).
        { char *err = NULL; sqlite3_exec(db, "ALTER TABLE characters ADD COLUMN hotbar TEXT NOT NULL DEFAULT ''", NULL, NULL, &err); sqlite3_free(err); }
        // --- ownership (v0.1.162, Dec 3, login removed): identity is
        // the persistent per-install client id, stored in
        // characters.owner ("" = unclaimed: created before the removal
        // or by the legacy/bot path). The accounts table and the
        // characters.account column from MMO phase 2 are gone with the
        // login system; old databases keep those columns/data
        // untouched, nothing reads them. Same migration pattern as
        // copper/embers/bot/hotbar: ALTER fails harmlessly when the
        // column already exists.
        { char *err = NULL; sqlite3_exec(db, "ALTER TABLE characters ADD COLUMN owner TEXT NOT NULL DEFAULT ''", NULL, NULL, &err); sqlite3_free(err); }
        // Accounts (protocol 280, Dec 12): online-only login table
        // (username PK lower-case, salt, iterated-SHA256 passhash,
        // reset-code hash, token hash + expiry, created). A legacy
        // MMO phase 2 accounts table is renamed aside inside.
        acct_ensure_schema(db);
        // --- inventory & equipment v1 (milestone step 4) ---
        execsql("CREATE TABLE IF NOT EXISTS rpg_inventory("
                "name TEXT NOT NULL,"
                "item TEXT NOT NULL,"
                "count INTEGER NOT NULL DEFAULT 1,"
                "ord INTEGER NOT NULL DEFAULT 0,"
                "PRIMARY KEY(name, item))");
        // Fixed bag slots (Dec 1, schema version 2): ord IS the slot
        // index 0..47 (ord = 0 is slot 0, a real position — the old
        // backfill below must never run again, it would rewrite slot 0).
        // Same migration pattern as characters.hotbar: ALTER fails
        // harmlessly when the column already exists (new DBs).
        { char *err = NULL; sqlite3_exec(db, "ALTER TABLE rpg_inventory ADD COLUMN ord INTEGER NOT NULL DEFAULT 0", NULL, NULL, &err); sqlite3_free(err); }
        migrateinvslots();
        execsql("CREATE TABLE IF NOT EXISTS rpg_equipment("
                "name TEXT NOT NULL,"
                "slot INTEGER NOT NULL,"
                "item TEXT NOT NULL,"
                "PRIMARY KEY(name, slot))");
        // --- quest chain v1: per-character quest state (additive) ---
        // Quest state (Dec 29 audit): one row per (character, quest),
        // PK serves every per-character lookup; the quest index serves
        // GM/support queries ("who is on quest N"). Definitions stay
        // in versioned quests.cfg (both sides parse the same file, so
        // client journal/markers need no definition sync); only state
        // is DB. Timestamps are additive migrations below.
        execsql("CREATE TABLE IF NOT EXISTS rpg_quests("
                "name TEXT NOT NULL,"
                "quest INTEGER NOT NULL,"
                "state INTEGER NOT NULL DEFAULT 0,"
                "kills INTEGER NOT NULL DEFAULT 0,"
                "accepted_at INTEGER NOT NULL DEFAULT 0,"
                "completed_at INTEGER NOT NULL DEFAULT 0,"
                "updated_at INTEGER NOT NULL DEFAULT 0,"
                "PRIMARY KEY(name, quest))");
        { char *err = NULL; sqlite3_exec(db, "ALTER TABLE rpg_quests ADD COLUMN accepted_at INTEGER NOT NULL DEFAULT 0", NULL, NULL, &err); sqlite3_free(err); }
        { char *err = NULL; sqlite3_exec(db, "ALTER TABLE rpg_quests ADD COLUMN completed_at INTEGER NOT NULL DEFAULT 0", NULL, NULL, &err); sqlite3_free(err); }
        { char *err = NULL; sqlite3_exec(db, "ALTER TABLE rpg_quests ADD COLUMN updated_at INTEGER NOT NULL DEFAULT 0", NULL, NULL, &err); sqlite3_free(err); }
        execsql("CREATE INDEX IF NOT EXISTS idx_rpg_quests_quest ON rpg_quests(quest, state)");
        // --- Call to Arms (Nov 1): per-mode battleground wins, additive ---
        // One row per (character, mode) won while a BGWINALL quest is active.
        // No migration: CREATE TABLE IF NOT EXISTS is harmless on existing DBs.
        execsql("CREATE TABLE IF NOT EXISTS rpg_bgmodewins("
                "name TEXT NOT NULL,"
                "mode TEXT NOT NULL,"
                "PRIMARY KEY(name, mode))");
        // --- quest engine v2: repeatables (fetch template), additive ---
        execsql("CREATE TABLE IF NOT EXISTS rpg_repeatables("
                "name TEXT NOT NULL,"
                "quest INTEGER NOT NULL,"
                "item TEXT NOT NULL DEFAULT '',"
                "amount INTEGER NOT NULL DEFAULT 0,"
                "readyat INTEGER NOT NULL DEFAULT 0,"
                "PRIMARY KEY(name, quest))");
        // --- crafting recipes (Phase 1, Oct 27): discovered-recipe rows ---
        // --- gathering skills (Dec 29, mining): additive, level derived ---
        execsql("CREATE TABLE IF NOT EXISTS rpg_skills("
                "name TEXT NOT NULL,"
                "skill INTEGER NOT NULL,"
                "xp INTEGER NOT NULL DEFAULT 0,"
                "PRIMARY KEY(name, skill))");
        execsql("CREATE TABLE IF NOT EXISTS rpg_recipes("
                "name TEXT NOT NULL,"
                "recipe TEXT NOT NULL,"
                "PRIMARY KEY(name, recipe))");
        // --- crafting Phase 2: timed stat buffs (additive) ---
        execsql("CREATE TABLE IF NOT EXISTS rpg_buffs("
                "name TEXT NOT NULL,"
                "attr INTEGER NOT NULL,"
                "magnitude INTEGER NOT NULL DEFAULT 0,"
                "expires INTEGER NOT NULL DEFAULT 0,"
                "PRIMARY KEY(name, attr))");
        // --- party + safety v1 (Oct 19): mute/block lists, additive ---
        execsql("CREATE TABLE IF NOT EXISTS rpg_mutes("
                "owner TEXT NOT NULL,"
                "target TEXT NOT NULL,"
                "PRIMARY KEY(owner, target))");
        execsql("CREATE TABLE IF NOT EXISTS rpg_blocks("
                "owner TEXT NOT NULL,"
                "target TEXT NOT NULL,"
                "PRIMARY KEY(owner, target))");
        // --- clan system v1 (Oct 19) ---
        execsql("CREATE TABLE IF NOT EXISTS rpg_clans("
                "id INTEGER PRIMARY KEY AUTOINCREMENT,"
                "name TEXT NOT NULL UNIQUE,"
                "tag TEXT NOT NULL,"
                "leader TEXT NOT NULL,"
                "created INTEGER NOT NULL DEFAULT 0)");
        execsql("CREATE TABLE IF NOT EXISTS rpg_clan_members("
                "clan_id INTEGER NOT NULL,"
                "name TEXT NOT NULL PRIMARY KEY,"
                "rank INTEGER NOT NULL DEFAULT 2)");
        // --- social window v1 (.148, Nov 25): rank store, action log, friends ---
        // Ranks are stored per clan (not the fixed 3-value enum): name +
        // privilege bitmask per rank index. Seeded lazily per clan by
        // clan_ranks_ensure() so pre-.148 clans pick up the 3 defaults.
        execsql("CREATE TABLE IF NOT EXISTS rpg_clan_ranks("
                "clan_id INTEGER NOT NULL,"
                "rank INTEGER NOT NULL,"
                "name TEXT NOT NULL,"
                "privs INTEGER NOT NULL DEFAULT 0,"
                "PRIMARY KEY(clan_id, rank))");
        execsql("CREATE TABLE IF NOT EXISTS rpg_clan_log("
                "clan_id INTEGER NOT NULL,"
                "ts INTEGER NOT NULL,"
                "actor TEXT NOT NULL,"
                "action TEXT NOT NULL,"
                "target TEXT NOT NULL DEFAULT '')");
        execsql("CREATE TABLE IF NOT EXISTS rpg_friends("
                "owner TEXT NOT NULL,"
                "friend TEXT NOT NULL,"
                "added INTEGER NOT NULL DEFAULT 0,"
                "PRIMARY KEY(owner, friend))");
        // .148 migrations (same ALTER pattern as copper/embers: fails
        // harmlessly when the column already exists).
        { char *err = NULL; sqlite3_exec(db, "ALTER TABLE rpg_clans ADD COLUMN motd TEXT NOT NULL DEFAULT ''", NULL, NULL, &err); sqlite3_free(err); }
        { char *err = NULL; sqlite3_exec(db, "ALTER TABLE rpg_clans ADD COLUMN info TEXT NOT NULL DEFAULT ''", NULL, NULL, &err); sqlite3_free(err); }
        { char *err = NULL; sqlite3_exec(db, "ALTER TABLE rpg_clan_members ADD COLUMN note TEXT NOT NULL DEFAULT ''", NULL, NULL, &err); sqlite3_free(err); }
        { char *err = NULL; sqlite3_exec(db, "ALTER TABLE rpg_clan_members ADD COLUMN onote TEXT NOT NULL DEFAULT ''", NULL, NULL, &err); sqlite3_free(err); }
        // Character-delete tombstones (Dec 23 2026): a server-side
        // delete records the name here so the behind-scenes local
        // import (one-time migration of pre-account local rows) can
        // never resurrect a deleted character from a stale client
        // local DB. Only an explicit manual create clears a
        // tombstone, so the name stays reusable by hand. Additive:
        // CREATE TABLE IF NOT EXISTS is harmless on existing DBs;
        // the tombstone helpers also ensure it lazily on the second
        // handle, so a delete/import before init() still sees it.
        execsql("CREATE TABLE IF NOT EXISTS rpg_char_tombstones("
                "name TEXT PRIMARY KEY COLLATE NOCASE,"
                "owner TEXT NOT NULL DEFAULT '',"
                "deleted_at INTEGER NOT NULL DEFAULT 0)");
        // GM support audit (Dec 12): verified-restore evidence + idempotent grants.
        execsql("CREATE TABLE IF NOT EXISTS rpg_gm_audit("
                "id INTEGER PRIMARY KEY, ts INTEGER NOT NULL, event TEXT NOT NULL,"
                "character TEXT NOT NULL, detail TEXT NOT NULL DEFAULT '')");
        execsql("CREATE TABLE IF NOT EXISTS rpg_gm_grants("
                "ticket INTEGER NOT NULL, character TEXT NOT NULL, action TEXT NOT NULL,"
                "detail TEXT NOT NULL DEFAULT '', ts INTEGER NOT NULL,"
                "PRIMARY KEY(ticket, action))");
        conoutf("rpg: character database open at %s (sqlite %s)", (const char *)dbfile, sqlite3_libversion());
    }

    void shutdown()
    {
        if(!db) return;
        sqlite3_close(db);
        db = NULL;
        cache.clear();
        buffcache.clear();
        conoutf("rpg: character database closed");
    }

    static bool loadrow(const char *name, int &level, int &xp, char *arch = NULL, int archmax = 0)
    {
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "SELECT level, xp, archetype, appearance FROM characters WHERE name=?1", -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
        bool found = sqlite3_step(st) == SQLITE_ROW;
        if(found)
        {
            level = sqlite3_column_int(st, 0); xp = sqlite3_column_int(st, 1);
            // Archetype: prefer the stored column, but fall back to deriving
            // from the model name (same logic as rpg_createchar) — the stored
            // value has proven unreliable across DB connections.
            const char *dbarch = (const char *)sqlite3_column_text(st, 2);
            const char *model = (const char *)sqlite3_column_text(st, 3);
            if(arch && archmax > 0)
            {
                if(dbarch && dbarch[0]) copystring(arch, dbarch, archmax);
                else if(model && model[0])
                {
                    copystring(arch, model, archmax);
                    char *u = strchr(arch, '_');
                    if(u) *u = '\0';
                    if(!strcmp(arch, "wizard") || !strcmp(arch, "sorceress")) copystring(arch, "magi", archmax);
                    if(arch[0] >= 'a' && arch[0] <= 'z') arch[0] -= 32;
                }
                else arch[0] = '\0';
            }
        }
        sqlite3_finalize(st);
        return found;
    }

    static void touchseen(const char *name)
    {
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "UPDATE characters SET last_seen=?1 WHERE name=?2", -1, &st, NULL) != SQLITE_OK) return;
        sqlite3_bind_int64(st, 1, (sqlite3_int64)time(NULL));
        sqlite3_bind_text(st, 2, name, -1, SQLITE_TRANSIENT);
        stepdone(db, st, "touchseen");
        sqlite3_finalize(st);
    }

    // v0.1.23 currency: forward declaration (loadcopper defined below, used by onconnect).
    static bool loadcopper(const char *name, int &copper);
    // PvP currency (Oct 31): same forward declaration for loadembers.
    static bool loadembers(const char *name, int &embers);
    // No-login ownership (v0.1.162, Dec 3): owner helpers defined with
    // the character select functions below; onconnect uses them for
    // the ownership check, so they are declared here.
    bool charowner(const char *name, char *owner, int max);
    bool claimchar_owner(const char *clientid, const char *name);
    int charcount_owner(const char *clientid);


    // Battleground instances (Dec 13, 2026): character snapshot from the
    // world database. Instance rpg.db files start empty (Step E: an
    // instance must never write world state), so without this a
    // redirected player loaded as a fresh level 1 with starter gear and
    // an empty bag ("naked, inventory gone"). When SS_WORLD_DB is set
    // (BG instances only; never on the world itself), onconnect first
    // copies the character row (minus map/position), inventory and
    // equipment from the world DB, opened read-only, into this
    // instance's DB. All instance writes stay local and are discarded;
    // Embers still bank back through the master (Step E). The copy
    // overwrites any stale local-import row for the same name.
    static void snapshot_from_world(const char *name)
    {
        const char *path = getenv("SS_WORLD_DB");
        if(!path || !path[0] || !db || !name || !name[0]) return;
        char uri[1024];
        snprintf(uri, sizeof(uri), "file:%s?mode=ro", path);
        sqlite3 *wdb = NULL;
        if(sqlite3_open_v2(uri, &wdb, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, NULL) != SQLITE_OK)
        {
            conoutf(CON_ERROR, "rpg: could not open world database '%s' for BG snapshot: %s", path, wdb ? sqlite3_errmsg(wdb) : "out of memory");
            if(wdb) sqlite3_close(wdb);
            return;
        }
        sqlite3_busy_timeout(wdb, 5000);
        sqlite3_stmt *st = NULL;
        bool found = false;
        if(sqlite3_prepare_v2(wdb, "SELECT level, xp, copper, embers, archetype, appearance, hotbar, owner FROM characters WHERE name=?1", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
            if(sqlite3_step(st) == SQLITE_ROW)
            {
                found = true;
                int level = sqlite3_column_int(st, 0), xp = sqlite3_column_int(st, 1);
                int copper = sqlite3_column_int(st, 2), embers = sqlite3_column_int(st, 3);
                const char *arch = (const char *)sqlite3_column_text(st, 4);
                const char *appear = (const char *)sqlite3_column_text(st, 5);
                const char *hotbar = (const char *)sqlite3_column_text(st, 6);
                const char *owner = (const char *)sqlite3_column_text(st, 7);
                char archbuf[64], appearbuf[128], hotbarbuf[256], ownerbuf[64];
                copystring(archbuf, arch ? arch : "", sizeof(archbuf));
                copystring(appearbuf, appear ? appear : "", sizeof(appearbuf));
                copystring(hotbarbuf, hotbar ? hotbar : "", sizeof(hotbarbuf));
                copystring(ownerbuf, owner ? owner : "", sizeof(ownerbuf));
                sqlite3_finalize(st); st = NULL;
                execsql("BEGIN");
                if(sqlite3_prepare_v2(db, "INSERT INTO characters(name, level, xp, copper, embers, archetype, appearance, hotbar, owner, created_at, last_seen) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?10) ON CONFLICT(name) DO UPDATE SET level=?2, xp=?3, copper=?4, embers=?5, archetype=?6, appearance=?7, hotbar=?8, owner=?9", -1, &st, NULL) == SQLITE_OK)
                {
                    sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
                    sqlite3_bind_int(st, 2, level); sqlite3_bind_int(st, 3, xp);
                    sqlite3_bind_int(st, 4, copper); sqlite3_bind_int(st, 5, embers);
                    sqlite3_bind_text(st, 6, archbuf, -1, SQLITE_TRANSIENT);
                    sqlite3_bind_text(st, 7, appearbuf, -1, SQLITE_TRANSIENT);
                    sqlite3_bind_text(st, 8, hotbarbuf, -1, SQLITE_TRANSIENT);
                    sqlite3_bind_text(st, 9, ownerbuf, -1, SQLITE_TRANSIENT);
                    sqlite3_bind_int64(st, 10, (sqlite3_int64)time(NULL));
                    stepdone(db, st, "snapshot character");
                    sqlite3_finalize(st); st = NULL;
                }
                // Inventory + equipment: replace local rows with the world's.
                const char *tables[2] = { "rpg_inventory", "rpg_equipment" };
                loopi(2)
                {
                    defformatstring(del)("DELETE FROM %s WHERE name=?1", tables[i]);
                    if(sqlite3_prepare_v2(db, del, -1, &st, NULL) == SQLITE_OK)
                    {
                        sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
                        stepdone(db, st, "snapshot clear");
                        sqlite3_finalize(st); st = NULL;
                    }
                }
                if(sqlite3_prepare_v2(wdb, "SELECT item, count, ord FROM rpg_inventory WHERE name=?1", -1, &st, NULL) == SQLITE_OK)
                {
                    sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
                    while(sqlite3_step(st) == SQLITE_ROW)
                    {
                        const char *item = (const char *)sqlite3_column_text(st, 0);
                        char itembuf[128]; copystring(itembuf, item ? item : "", sizeof(itembuf));
                        int count = sqlite3_column_int(st, 1), ord = sqlite3_column_int(st, 2);
                        sqlite3_stmt *ins = NULL;
                        if(sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO rpg_inventory(name, item, count, ord) VALUES(?1,?2,?3,?4)", -1, &ins, NULL) == SQLITE_OK)
                        {
                            sqlite3_bind_text(ins, 1, name, -1, SQLITE_TRANSIENT);
                            sqlite3_bind_text(ins, 2, itembuf, -1, SQLITE_TRANSIENT);
                            sqlite3_bind_int(ins, 3, count); sqlite3_bind_int(ins, 4, ord);
                            stepdone(db, ins, "snapshot inventory");
                            sqlite3_finalize(ins);
                        }
                    }
                    sqlite3_finalize(st); st = NULL;
                }
                if(sqlite3_prepare_v2(wdb, "SELECT slot, item FROM rpg_equipment WHERE name=?1", -1, &st, NULL) == SQLITE_OK)
                {
                    sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
                    while(sqlite3_step(st) == SQLITE_ROW)
                    {
                        int slot = sqlite3_column_int(st, 0);
                        const char *item = (const char *)sqlite3_column_text(st, 1);
                        char itembuf[128]; copystring(itembuf, item ? item : "", sizeof(itembuf));
                        sqlite3_stmt *ins = NULL;
                        if(sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO rpg_equipment(name, slot, item) VALUES(?1,?2,?3)", -1, &ins, NULL) == SQLITE_OK)
                        {
                            sqlite3_bind_text(ins, 1, name, -1, SQLITE_TRANSIENT);
                            sqlite3_bind_int(ins, 2, slot);
                            sqlite3_bind_text(ins, 3, itembuf, -1, SQLITE_TRANSIENT);
                            stepdone(db, ins, "snapshot equipment");
                            sqlite3_finalize(ins);
                        }
                    }
                    sqlite3_finalize(st); st = NULL;
                }
                execsql("COMMIT");
                conoutf("rpg: BG snapshot for '%s' from world database (level %d, xp %d)", name, level, xp);
            }
        }
        if(st) sqlite3_finalize(st);
        if(!found) conoutf("rpg: BG snapshot: '%s' not in world database, keeping local row", name);
        sqlite3_close(wdb);
    }

    bool onconnect(const char *name, const char *clientid)
    {
        if(!db || !name || !name[0]) return false;
        snapshot_from_world(name); // BG instances only (SS_WORLD_DB); no-op elsewhere
        // Load-path profiling (Oct 22, fix-list item 1): gated, silent by default.
#ifdef CLIENT
        int t0 = game::rpg_loadprofile ? SDL_GetTicks() : 0;
#endif
        int level = 1, xp = 0;
        char archbuf[32]; archbuf[0] = '\0';
        bool existed = loadrow(name, level, xp, archbuf, sizeof(archbuf));
        // No-login ownership (v0.1.162, Dec 3): with a client id, the
        // row must belong to it. An unclaimed row is claimed here (cap
        // permitting); a row owned by another client refuses (false).
        // Callers pre-check with char_canenter so a refusal never
        // strands a connected client; this is the backstop. NULL/"" is
        // the legacy/bot path: rows stay unclaimed.
        bool hasclient = clientid && clientid[0];
        if(hasclient && existed)
        {
            char owner[64]; owner[0] = '\0';
            if(!charowner(name, owner, sizeof(owner))) return false;
            if(owner[0] && strcmp(owner, clientid))
            {
                conoutf("rpg: character '%s' belongs to another player — load refused", name);
                return false;
            }
            if(!owner[0])
            {
                if(!claimchar_owner(clientid, name))
                {
                    conoutf("rpg: character '%s' could not be claimed (cap or race) — load refused", name);
                    return false;
                }
            }
        }
        if(!existed)
        {
            sqlite3_stmt *st = NULL;
            if(hasclient)
            {
                if(sqlite3_prepare_v2(db, "INSERT INTO characters(name, level, xp, created_at, last_seen, owner) VALUES(?1, 1, 0, ?2, ?2, ?3)", -1, &st, NULL) == SQLITE_OK)
                {
                    sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
                    sqlite3_bind_int64(st, 2, (sqlite3_int64)time(NULL));
                    sqlite3_bind_text(st, 3, clientid, -1, SQLITE_TRANSIENT);
                    stepdone(db, st, "onconnect");
                    sqlite3_finalize(st);
                }
            }
            else if(sqlite3_prepare_v2(db, "INSERT INTO characters(name, level, xp, created_at, last_seen) VALUES(?1, 1, 0, ?2, ?2)", -1, &st, NULL) == SQLITE_OK)
            {
                sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
                sqlite3_bind_int64(st, 2, (sqlite3_int64)time(NULL));
                stepdone(db, st, "onconnect");
                sqlite3_finalize(st);
            }
            conoutf("rpg: created character '%s' (level 1, xp 0)", name);
        }
        else
        {
            touchseen(name);
            conoutf("rpg: loaded character '%s' (level %d, xp %d)", name, level, xp);
        }
        cachedchar cc;
        cc.level = level; cc.xp = xp;
        // v0.1.23 currency: copper loads from DB (fresh chars get
        // STARTING_COPPER via the createchar INSERT; old chars load saved
        // value, 0 when the column is missing/empty).
        { int c = 0; cc.copper = loadcopper(name, c) ? c : 0; }
        // PvP currency (Oct 31): Embers load the same way (fresh chars 0;
        // the earn path — battleground kills/wins — is a separate piece).
        { int e = 0; cc.embers = loadembers(name, e) ? e : 0; }
        initcaststate(cc, level, -1); // mana full, abilities ready; regen starts on first tick
        initinv(cc);
        cache[std::string(name)] = cc;
        // Phase 2 buffs are session-bound: a fresh login never inherits
        // prior-session rows (logout deletes them; this purge covers an
        // unclean disconnect where ondisconnect never ran).
        clearbuffs(name);
        // --- inventory & equipment v1 (milestone step 4) ---
        loadinv(name); // rows into the session cache (no-op when none)
        // --- quest engine v2: quest rows + repeatable rows into the session caches ---
        questcacheload(name);
        rpcacheload(name);
        // Starter kit: new characters, OR existing characters with no items
        // at all (rpg_createchar inserts the DB row before onconnect runs, so
        // !existed is false for fresh characters — they arrive with an empty
        // pack and nothing equipped). v0.1.8 fix 9: rangers get the wooden
        // bow, everyone else the puglin stick. Archetype comes from the
        // loadrow above (same DB handle, no fragile re-query).
        // Fixed slots: getinventory emits all 48 slots (empty = -1),
        // so count OCCUPIED slots — an empty bag still emits 48 entries.
        itemstack invcheck[BAG_SLOTS]; int ninv = 0, owned = 0;
        getinventory(name, invcheck, BAG_SLOTS, ninv);
        loopi(ninv) if(invcheck[i].item >= 0) owned++;
        bool hasitems = owned > 0 || equippeditem(name, SLOT_MAINHAND) >= 0;
        if(!existed || !hasitems)
        {
            // starter kit: a class weapon in hand and two potions in the pack
            // (v0.1.8 fix 9: rangers start with the wooden bow, not a
            // stick/mace; everyone else keeps the puglin stick).
            // Archetype derived from the character's MODEL via charmodel()
            // (reliable) — the stored archetype column is empty due to a DB
            // write issue. Same derivation logic as rpg_createchar.
            char arch[32]; arch[0] = '\0';
            char modeldir[64]; modeldir[0] = '\0';
            if(charmodel(name, modeldir, sizeof(modeldir)) && modeldir[0])
            {
                copystring(arch, modeldir, sizeof(arch));
                char *u = strchr(arch, '_');
                if(u) *u = '\0';
                if(!strcmp(arch, "wizard") || !strcmp(arch, "sorceress")) copystring(arch, "magi", sizeof(arch));
                if(arch[0] >= 'a' && arch[0] <= 'z') arch[0] -= 32;
            }
            int bowid = finditem("wooden_bow");
            int staffid = finditem("wooden_staff");
            int swordid = finditem("warrior_sword");
            // Class restrictions hold from level 1 (Ed, Dec 17 2026):
            // Ranger bow, Magi staff, Warrior sword. The uncategorized
            // puglin stick is only the fallback if a class weapon item
            // is missing from the item table.
            const char *starter = (!strcmp(arch, "Ranger") && bowid >= 0)
                ? "wooden_bow" : (!strcmp(arch, "Magi") && staffid >= 0)
                ? "wooden_staff" : (!strcmp(arch, "Warrior") && swordid >= 0)
                ? "warrior_sword" : "puglin_stick";
            additem(name, starter, 1);
            equipitem(name, starter);
            // Magi also start with the Liber Umbrarum in the off-hand
            // (Ed, Nov 15): the spellbook is part of the Magi from level 1.
            if(!strcmp(arch, "Magi") && finditem("pvp_magi_book") >= 0)
            {
                additem(name, "pvp_magi_book", 1);
                equipitem(name, "pvp_magi_book");
            }
            // Warrior also starts with the Iron Buckler in the off-hand
            // (Ed, Nov 29): the shield is part of the Warrior from level 1.
            if(!strcmp(arch, "Warrior") && finditem("pvp_warrior_shield") >= 0)
            {
                additem(name, "pvp_warrior_shield", 1);
                equipitem(name, "pvp_warrior_shield");
            }
            additem(name, "health_potion", 2);
        }
        // v0.1.8 fix 9 (migration): rangers created before the bow starter
        // kit keep everything they own; grant + equip a wooden bow only if
        // they don't have one. Nothing is ever removed (equipitem swaps the
        // old weapon back into the pack).
        {
            // Derive archetype from model (charmodel is reliable; the stored
            // archetype column is not).
            char march[32]; march[0] = '\0';
            char mmodel[64]; mmodel[0] = '\0';
            if(charmodel(name, mmodel, sizeof(mmodel)) && mmodel[0])
            {
                copystring(march, mmodel, sizeof(march));
                char *u = strchr(march, '_');
                if(u) *u = '\0';
                if(!strcmp(march, "wizard") || !strcmp(march, "sorceress")) copystring(march, "magi", sizeof(march));
                if(march[0] >= 'a' && march[0] <= 'z') march[0] -= 32;
            }
            if(!strcmp(march, "Ranger") &&
               finditem("wooden_bow") >= 0 && itemcount(name, "wooden_bow") <= 0)
            {
                int mainhand = equippeditem(name, SLOT_MAINHAND);
                if(mainhand < 0 || strcmp(item(mainhand).id, "wooden_bow"))
                {
                    additem(name, "wooden_bow", 1);
                    if(equipitem(name, "wooden_bow"))
                        conoutf("rpg: '%s' (Ranger) issued a Wooden Bow", name);
                }
            }
            // Wooden Staff migration (mirror of the bow migration): Magi
            // created before the staff starter kit keep everything they own;
            // grant + equip a wooden staff only if they don't have one.
            // Nothing is ever removed (equipitem swaps the old weapon back
            // into the pack).
            if(!strcmp(march, "Magi") &&
               finditem("wooden_staff") >= 0 && itemcount(name, "wooden_staff") <= 0)
            {
                int mainhand = equippeditem(name, SLOT_MAINHAND);
                if(mainhand < 0 || strcmp(item(mainhand).id, "wooden_staff"))
                {
                    additem(name, "wooden_staff", 1);
                    if(equipitem(name, "wooden_staff"))
                        conoutf("rpg: '%s' (Magi) issued a Wooden Staff", name);
                }
            }
            // Liber Umbrarum migration (mirror of the staff migration):
            // Magi created before the book starter kit keep everything
            // they own; grant + equip a Liber Umbrarum only if they
            // don't have one. Nothing is ever removed.
            if(!strcmp(march, "Magi") &&
               finditem("pvp_magi_book") >= 0 && itemcount(name, "pvp_magi_book") <= 0)
            {
                int offhand = equippeditem(name, SLOT_OFFHAND);
                if(offhand < 0 || strcmp(item(offhand).id, "pvp_magi_book"))
                {
                    additem(name, "pvp_magi_book", 1);
                    if(equipitem(name, "pvp_magi_book"))
                        conoutf("rpg: '%s' (Magi) issued a Liber Umbrarum", name);
                }
            }
            // Iron Buckler migration (mirror of the book migration):
            // Warriors created before the shield starter kit keep
            // everything they own; grant + equip an Iron Buckler only
            // if they don't have one. Nothing is ever removed.
            if(!strcmp(march, "Warrior") &&
               finditem("pvp_warrior_shield") >= 0 && itemcount(name, "pvp_warrior_shield") <= 0)
            {
                int offhand = equippeditem(name, SLOT_OFFHAND);
                if(offhand < 0 || strcmp(item(offhand).id, "pvp_warrior_shield"))
                {
                    additem(name, "pvp_warrior_shield", 1);
                    if(equipitem(name, "pvp_warrior_shield"))
                        conoutf("rpg: '%s' (Warrior) issued an Iron Buckler", name);
                }
            }
            // Warrior Sword migration (Dec 17 2026, class restrictions):
            // Warriors created before the sword starter kit hold the
            // uncategorized puglin stick. Grant + equip the Warrior
            // Sword only when the main hand is empty or still that
            // stick, so a Warrior who already earned a mace/sword is
            // never downgraded. Nothing is removed (equip swaps the
            // stick back into the pack).
            if(!strcmp(march, "Warrior") &&
               finditem("warrior_sword") >= 0 && itemcount(name, "warrior_sword") <= 0)
            {
                int mainhand = equippeditem(name, SLOT_MAINHAND);
                if(mainhand < 0 || !strcmp(item(mainhand).id, "puglin_stick"))
                {
                    additem(name, "warrior_sword", 1);
                    if(equipitem(name, "warrior_sword"))
                        conoutf("rpg: '%s' (Warrior) issued a Warrior Sword", name);
                }
            }
        }
#ifdef CLIENT
        if(game::rpg_loadprofile) conoutf("rpgprof: rpg::onconnect(%s): character+inventory+quest DB load %dms", name, SDL_GetTicks()-t0);
#endif
        return existed;
    }

    // Load rpg_inventory + rpg_equipment rows for a cached character.
    // Silently ignores rows for unknown items (table grew since the row was written).
    static void loadinv(const char *name)
    {
        cachedchar *cc = findcached(name);
        if(!cc || !db) return;
        initinv(*cc);
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "SELECT item, count, ord FROM rpg_inventory WHERE name=?1 ORDER BY ord, rowid", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
            while(sqlite3_step(st) == SQLITE_ROW)
            {
                const char *itemid = (const char *)sqlite3_column_text(st, 0);
                int count = sqlite3_column_int(st, 1);
                int slot = sqlite3_column_int(st, 2);
                int id = finditem(itemid);
                // Slot 0..47 only. Rows with ord outside that range are
                // parked overflow from a pre-slot bag (>48 items): they
                // stay in the database untouched (saveinv never deletes
                // them) but are not loaded — the 48-slot bag cannot show
                // them. See migrateinvslots() in init().
                if(id >= 0 && count > 0 && slot >= 0 && slot < BAG_SLOTS && cc->invslot[slot] < 0)
                {
                    cc->inv[id] = count;
                    cc->invslot[slot] = id;
                }
            }
            sqlite3_finalize(st);
        }
        invslotfix(*cc);
        if(sqlite3_prepare_v2(db, "SELECT slot, item FROM rpg_equipment WHERE name=?1", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
            while(sqlite3_step(st) == SQLITE_ROW)
            {
                int slot = sqlite3_column_int(st, 0);
                const char *itemid = (const char *)sqlite3_column_text(st, 1);
                int id = finditem(itemid);
                if(id >= 0 && slot >= 0 && slot < SLOT_COUNT && item(id).slot == slot) cc->equipped[slot] = id;
            }
            sqlite3_finalize(st);
        }
    }

    void savepos(const char *name, const char *map, float x, float y, float z, float yaw)
    {
        if(!db || !name || !name[0]) return;
        std::map<std::string, cachedchar>::iterator it = cache.find(std::string(name));
        if(it == cache.end())
        {
            // not in cache: make sure a row exists, then update position only
            int level = 1, xp = 0;
            loadrow(name, level, xp);
            cachedchar cc; cc.level = level; cc.xp = xp;
            initinv(cc);
            it = cache.insert(std::make_pair(std::string(name), cc)).first;
        }
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "UPDATE characters SET level=?1, xp=?2, map=?3, posx=?4, posy=?5, posz=?6, yaw=?7, last_seen=?8 WHERE name=?9", -1, &st, NULL) != SQLITE_OK) return;
        sqlite3_bind_int(st, 1, it->second.level);
        sqlite3_bind_int(st, 2, it->second.xp);
        sqlite3_bind_text(st, 3, map ? map : "", -1, SQLITE_TRANSIENT);
        sqlite3_bind_double(st, 4, x);
        sqlite3_bind_double(st, 5, y);
        sqlite3_bind_double(st, 6, z);
        sqlite3_bind_double(st, 7, yaw);
        sqlite3_bind_int64(st, 8, (sqlite3_int64)time(NULL));
        sqlite3_bind_text(st, 9, name, -1, SQLITE_TRANSIENT);
        stepdone(db, st, "savepos");
        sqlite3_finalize(st);
    }

    void ondisconnect(const char *name, const char *map, float x, float y, float z, float yaw)
    {
        if(!db || !name || !name[0]) return;
        // MMO hardening (Nov 27): position + inventory + buff-clear
        // persist as one transaction, so a crash mid-logout can never
        // leave position and inventory from different moments. The
        // saveinv body runs through saveinv_locked (same statements,
        // no second BEGIN). If BEGIN fails the three calls run as
        // autocommits, exactly as before; execsql already logs it.
        bool intxn = execsql("BEGIN IMMEDIATE");
        savepos(name, map, x, y, z, yaw);
        saveinv_locked(name);
        // Phase 2 buffs: cleared on logout/disconnect by design (death never calls this).
        clearbuffs(name);
        if(intxn) execsql("COMMIT");
        // quest engine v2: quest + repeatable rows are already write-through; drop the session views
        questcache.erase(std::string(name));
        rpcache.erase(std::string(name));
        cache.erase(std::string(name));
        conoutf("rpg: saved character '%s'", name);
    }

    int awardxp(const char *name, int amount, bool *leveledup)
    {
        if(!db || !name || !name[0]) return -1;
        std::map<std::string, cachedchar>::iterator it = cache.find(std::string(name));
        if(it == cache.end())
        {
            int level = 1, xp = 0;
            if(!loadrow(name, level, xp)) return -1;
            cachedchar cc; cc.level = level; cc.xp = xp;
            initinv(cc);
            it = cache.insert(std::make_pair(std::string(name), cc)).first;
        }
        it->second.xp += amount;
        bool leveled = false;
        while(it->second.level < MAX_LEVEL && it->second.xp >= XP_TABLE[it->second.level + 1])
        {
            it->second.level++;
            leveled = true;
        }
        // write-through: level+xp persist immediately (crash-safe)
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "UPDATE characters SET level=?1, xp=?2, last_seen=?3 WHERE name=?4", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_int(st, 1, it->second.level);
            sqlite3_bind_int(st, 2, it->second.xp);
            sqlite3_bind_int64(st, 3, (sqlite3_int64)time(NULL));
            sqlite3_bind_text(st, 4, name, -1, SQLITE_TRANSIENT);
            stepdone(db, st, "awardxp");
            sqlite3_finalize(st);
        }
        if(leveledup) *leveledup = leveled;
        conoutf("rpg: '%s' +%d xp (level %d, xp %d)%s", name, amount, it->second.level, it->second.xp, leveled ? " -- LEVEL UP" : "");
        return it->second.level;
    }

    bool getstats(const char *name, int &level, int &xp)
    {
        if(!db || !name || !name[0]) return false;
        std::map<std::string, cachedchar>::iterator it = cache.find(std::string(name));
        if(it != cache.end()) { level = it->second.level; xp = it->second.xp; return true; }
        return loadrow(name, level, xp);
    }

    // --- currency v1 (v0.1.23): copper/silver/gold, stored as total copper ---
    static bool loadcopper(const char *name, int &copper)
    {
        if(!db || !name || !name[0]) return false;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "SELECT copper FROM characters WHERE name=?1", -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
        bool found = sqlite3_step(st) == SQLITE_ROW;
        if(found) copper = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
        return found;
    }
    static void savecopper(const char *name, int copper)
    {
        if(!db || !name || !name[0]) return;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "UPDATE characters SET copper=?1 WHERE name=?2", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_int(st, 1, copper);
            sqlite3_bind_text(st, 2, name, -1, SQLITE_TRANSIENT);
            stepdone(db, st, "savecopper");
            sqlite3_finalize(st);
        }
    }
    int getcopper(const char *name)
    {
        if(!db || !name || !name[0]) return -1;
        cachedchar *cc = findcached(name);
        if(cc) return cc->copper;
        int copper = 0;
        return loadcopper(name, copper) ? copper : -1;
    }
    int addcopper(const char *name, int amount)
    {
        if(!db || !name || !name[0]) return -1;
        cachedchar *cc = findcached(name);
        if(!cc)
        {
            int copper = 0;
            if(!loadcopper(name, copper)) return -1;
            cachedchar tmp; tmp.level = 1; tmp.xp = 0; tmp.copper = copper;
            initinv(tmp);
            cc = &cache.insert(std::make_pair(std::string(name), tmp)).first->second;
        }
        cc->copper += amount;
        if(cc->copper < 0) cc->copper = 0;
        savecopper(name, cc->copper);
        return cc->copper;
    }
    bool spendcopper(const char *name, int amount)
    {
        if(amount < 0) return false;
        int cur = getcopper(name);
        if(cur < 0 || cur < amount) return false;
        addcopper(name, -amount);
        return true;
    }

    // --- PvP currency (Oct 31): Embers, mirroring copper exactly ---
    // Per-character balance in characters.embers (CREATE TABLE for new
    // DBs + ALTER migration for existing ones, same as copper).
    // Write-through via the session cache; never charged as copper.
    static bool loadembers(const char *name, int &embers)
    {
        if(!db || !name || !name[0]) return false;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "SELECT embers FROM characters WHERE name=?1", -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
        bool found = sqlite3_step(st) == SQLITE_ROW;
        if(found) embers = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
        return found;
    }
    static void saveembers(const char *name, int embers)
    {
        if(!db || !name || !name[0]) return;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "UPDATE characters SET embers=?1 WHERE name=?2", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_int(st, 1, embers);
            sqlite3_bind_text(st, 2, name, -1, SQLITE_TRANSIENT);
            stepdone(db, st, "saveembers");
            sqlite3_finalize(st);
        }
    }
    int getembers(const char *name)
    {
        if(!db || !name || !name[0]) return -1;
        cachedchar *cc = findcached(name);
        if(cc) return cc->embers;
        int embers = 0;
        return loadembers(name, embers) ? embers : -1;
    }
    int addembers(const char *name, int amount)
    {
        if(!db || !name || !name[0]) return -1;
        cachedchar *cc = findcached(name);
        if(!cc)
        {
            int embers = 0;
            if(!loadembers(name, embers)) return -1;
            cachedchar tmp; tmp.level = 1; tmp.xp = 0; tmp.copper = 0; tmp.embers = embers;
            initinv(tmp);
            cc = &cache.insert(std::make_pair(std::string(name), tmp)).first->second;
        }
        cc->embers += amount;
        if(cc->embers < 0) cc->embers = 0;
        saveembers(name, cc->embers);
        return cc->embers;
    }
    void gm_audit(const char *event, const char *name, const char *detail)
    {
        if(!db || !event || !name) return;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "INSERT INTO rpg_gm_audit(ts,event,character,detail) VALUES(strftime('%s','now'),?1,?2,?3)", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, event, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 2, name, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 3, detail ? detail : "", -1, SQLITE_TRANSIENT);
            stepdone(db, st, "gm_audit"); sqlite3_finalize(st);
        }
        conoutf("rpg: gm-audit %s character=%s %s", event, name, detail ? detail : "");
    }
    // True only first time per (ticket,action): idempotent GM grants.
    bool gm_grant_once(int ticket, const char *name, const char *action, const char *detail)
    {
        if(!db || ticket <= 0 || !name || !action) return false;
        sqlite3_stmt *st = NULL; bool first = false;
        if(sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO rpg_gm_grants(ticket,character,action,detail,ts) VALUES(?1,?2,?3,?4,strftime('%s','now'))", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_int(st, 1, ticket);
            sqlite3_bind_text(st, 2, name, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 3, action, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 4, detail ? detail : "", -1, SQLITE_TRANSIENT);
            if(sqlite3_step(st) == SQLITE_DONE) first = sqlite3_changes(db) > 0;
            sqlite3_finalize(st);
        }
        if(first) gm_audit("gm_grant", name, detail);
        return first;
    }
    bool spendembers(const char *name, int amount)
    {
        if(amount < 0) return false;
        int cur = getembers(name);
        if(cur < 0 || cur < amount) return false;
        addembers(name, -amount);
        return true;
    }
    int sellprice(int itemidx)
    {
        if(itemidx < 0 || itemidx >= itemcount()) return 0;
        int v = item(itemidx).value;
        if(v <= 0) return 0;
        return v / SELL_DIVISOR;
    }

    // --- ability layer v1: session state (milestone step 3) ---

    bool getmana(const char *name, int &mana, int &maxmana)
    {
        cachedchar *cc = findcached(name);
        if(!cc) return false;
        mana = cc->mana;
        maxmana = maxmanafor(name, cc->level); // Phase 3: gear+buff Wisdom count
        return true;
    }

    bool castready(const char *name, int ability, int now, int &waitms)
    {
        waitms = 0;
        if(!validability(ability)) return false;
        cachedchar *cc = findcached(name);
        if(!cc) return false;
        int ready_at = cc->lastcast[ability] + rpg::ability(ability).cooldownms;
        if(now < ready_at) { waitms = ready_at - now; return false; }
        cc->lastcast[ability] = now; // consume the cooldown only on a validated cast
        return true;
    }

    bool spendmana(const char *name, int cost)
    {
        cachedchar *cc = findcached(name);
        if(!cc || cc->mana < cost) return false;
        cc->mana -= cost;
        return true;
    }

    void notecombat(const char *name, int now)
    {
        cachedchar *cc = findcached(name);
        if(cc) cc->lastcombatms = now;
    }

    int lastcombat(const char *name)
    {
        cachedchar *cc = findcached(name);
        return cc ? cc->lastcombatms : -1;
    }

    void regen(int now)
    {
        if(!db) return;
        for(std::map<std::string, cachedchar>::iterator it = cache.begin(); it != cache.end(); ++it)
        {
            cachedchar &cc = it->second;
            if(cc.lastregen < 0) { cc.lastregen = now; continue; } // first tick: start the clock
            int dt = now - cc.lastregen;
            if(dt >= 1000)
            {
                int cap = maxmanafor(it->first.c_str(), cc.level); // Phase 3: gear+buff Wisdom count
                cc.mana = min(cap, cc.mana + dt*stat_manaregen(cc.level, gearbonus(it->first.c_str(), ATTR_WISDOM) + buffbonus(it->first.c_str(), ATTR_WISDOM))/1000);
                // Oct 20 regen rule: out of combat (no damage dealt or taken
                // for REGEN_DELAY_MS), mana also climbs at the slow regen
                // rate until full. This stacks on the Wisdom regen above,
                // which keeps running in combat exactly as before.
                if(cc.lastcombatms < 0 || now - cc.lastcombatms >= REGEN_DELAY_MS)
                {
                    int rate = max(REGEN_RATE_MIN, cap*REGEN_RATE_PCT/100);
                    cc.mana = min(cap, cc.mana + dt*rate/1000);
                }
                cc.lastregen = now;
            }
        }
    }

    // --- test-only monster pinning (milestone step 3) ---
    static std::set<int> pinnedmonsters;

    void pinmonster(int clientnum)
    {
        pinnedmonsters.insert(clientnum);
    }

    void unpinmonster(int clientnum)
    {
        pinnedmonsters.erase(clientnum);
    }

    bool ispinmonster(int clientnum)
    {
        return pinnedmonsters.find(clientnum) != pinnedmonsters.end();
    }

    // --- inventory & equipment v1 (milestone step 4) ---
    // The RPG layer (equipment effects, loot, abilities-as-RPG) lives on the
    // RPG maps only: rpg_01 is the world, krpg the battleground test map,
    // ctf_twinkeeps_b1 the CTF castle map (Abbott's CTF queue retarget, v0.1.40),
    // koth_riverbend_b1 the KOTH map and tff_craterbattlefield_b1 the TFF
    // map (Abbott's KOTH/TFF queues, Nov 6).
    // Everything else keeps pure FPS behavior.
    bool mapactive(const char *map)
    {
        if(!map || !map[0]) return false;
        return !strcmp(map, "rpg_01") || !strcmp(map, "krpg") || !strcmp(map, "ctf_twinkeeps_b1") || !strcmp(map, "koth_riverbend_b1") || !strcmp(map, "tff_craterbattlefield_b1");
    }

    bool bgmap(const char *map)
    {
        if(!map || !map[0]) return false;
        return !strcmp(map, "ctf_twinkeeps_b1") || !strcmp(map, "koth_riverbend_b1") || !strcmp(map, "tff_craterbattlefield_b1");
    }

    // Write the session cache's inventory + equipment rows for one character.
    // Delete + reinsert is simple and always consistent for these small sets.
    // MMO hardening (Nov 27): the body runs inside a transaction owned by
    // the caller. saveinv() owns one for its standalone callers
    // (additem/removeitem); ondisconnect() owns one that also covers
    // savepos + clearbuffs. Split so neither path can nest a BEGIN inside
    // the other's transaction (SQLite rejects that, and a COMMIT issued by
    // the inner call would commit the outer transaction early). Returns
    // false if any statement failed; true when there was nothing cached
    // (nothing to write is not a failure).
    static bool saveinv_locked(const char *name)
    {
        cachedchar *cc = findcached(name);
        if(!cc || !db || !name || !name[0]) return true;
        bool ok = true;
        sqlite3_stmt *st = NULL;
        // Fixed slots: delete only slotted rows (ord 0..47). Parked
        // overflow rows (ord >= 48, from a pre-slot bag with >48 items)
        // stay in the database untouched, so a save never destroys an
        // item the 48-slot bag cannot show.
        if(sqlite3_prepare_v2(db, "DELETE FROM rpg_inventory WHERE name=?1 AND ord < 48", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
            if(sqlite3_step(st) != SQLITE_DONE) ok = false;
            sqlite3_finalize(st);
        }
        else ok = false;
        if(sqlite3_prepare_v2(db, "DELETE FROM rpg_equipment WHERE name=?1", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
            if(sqlite3_step(st) != SQLITE_DONE) ok = false;
            sqlite3_finalize(st);
        }
        else ok = false;
        invslotfix(*cc); // never write a ghost or drop an owned item
        loopi(BAG_SLOTS)
        {
            int id = cc->invslot[i];
            if(id < 0) continue; // empty slot: a real gap, nothing to write
            std::map<int, int>::iterator it = cc->inv.find(id);
            if(it == cc->inv.end() || it->second <= 0) continue;
            if(sqlite3_prepare_v2(db, "INSERT INTO rpg_inventory(name, item, count, ord) VALUES(?1, ?2, ?3, ?4)", -1, &st, NULL) == SQLITE_OK)
            {
                sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(st, 2, item(id).id, -1, SQLITE_TRANSIENT);
                sqlite3_bind_int(st, 3, it->second);
                sqlite3_bind_int(st, 4, i); // ord IS the slot index 0..47
                if(sqlite3_step(st) != SQLITE_DONE) ok = false;
                sqlite3_finalize(st);
            }
            else ok = false;
        }
        // Parked overflow: owned items with no display slot (only
        // reachable if the bag somehow holds >48 distinct items) are
        // preserved with ord 1000+ rather than dropped, so a save never
        // destroys an item. INSERT OR REPLACE: a parked row for the same
        // item survives from the previous save (the DELETE above only
        // removes slotted rows, ord < 48), so a plain INSERT would fail
        // the PRIMARY KEY every save after the first. loadinv skips them
        // on the next load.
        for(std::map<int, int>::iterator it = cc->inv.begin(); it != cc->inv.end(); ++it)
        {
            if(it->second <= 0 || invslotfind(*cc, it->first) >= 0) continue;
            conoutf("rpg: WARNING: parking unslotted owned item %s (bag over 48 distinct items)", item(it->first).id);
            if(sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO rpg_inventory(name, item, count, ord) VALUES(?1, ?2, ?3, ?4)", -1, &st, NULL) == SQLITE_OK)
            {
                sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(st, 2, item(it->first).id, -1, SQLITE_TRANSIENT);
                sqlite3_bind_int(st, 3, it->second);
                sqlite3_bind_int(st, 4, 1000);
                if(sqlite3_step(st) != SQLITE_DONE) ok = false;
                sqlite3_finalize(st);
            }
            else ok = false;
        }
        loopi(SLOT_COUNT)
        {
            if(cc->equipped[i] < 0) continue;
            if(sqlite3_prepare_v2(db, "INSERT INTO rpg_equipment(name, slot, item) VALUES(?1, ?2, ?3)", -1, &st, NULL) == SQLITE_OK)
            {
                sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
                sqlite3_bind_int(st, 2, i);
                sqlite3_bind_text(st, 3, item(cc->equipped[i]).id, -1, SQLITE_TRANSIENT);
                if(sqlite3_step(st) != SQLITE_DONE) ok = false;
                sqlite3_finalize(st);
            }
            else ok = false;
        }
        return ok;
    }

    void saveinv(const char *name)
    {
        if(!db || !name || !name[0]) return;
        // Standalone callers (additem/removeitem) get one transaction for
        // the whole delete + reinsert, so a crash can never leave an empty
        // pack. One COMMIT also replaces one fsync per statement, so this
        // is cheaper on the tick than the old per-statement autocommits.
        if(!execsql("BEGIN IMMEDIATE")) return; // execsql already logs
        if(saveinv_locked(name)) execsql("COMMIT");
        else execsql("ROLLBACK");
    }

    static const questobjective *stageobj(const queststage *qs, int type); // defined with quest persistence below
    bool additem(const char *name, const char *itemid, int count)
    {
        cachedchar *cc = findcached(name);
        int id = finditem(itemid);
        if(!cc || id < 0 || count <= 0) return false;
        bool existed = cc->inv.find(id) != cc->inv.end();
        if(!existed)
        {
            // New stack goes to the FIRST FREE slot (Dec 1, Ed's word):
            // a gap left by a used / dropped / sold item fills before
            // the end. A full 48-slot bag refuses the item (false) —
            // buyers get a refund and crafters their ingredients back
            // at the call sites; quest grants fail the action.
            int slot = invslotfirstfree(*cc);
            if(slot < 0) return false;
            cc->invslot[slot] = id;
        }
        cc->inv[id] += count;
        saveinv(name);
        // Fetch objectives progress on item gain (Dec 11): emit for
        // every active fetch quest whose rolled item just arrived.
        // (Losses do not emit; the tracker resyncs on the next sync.)
        loopi(questdefcount())
        {
            const questdef *qd = questdefbyindex(i);
            const queststage *qs = queststageof(qd, queststate(name, qd->qid));
            if(!qs) continue;
            const questobjective *cob = stageobj(qs, QOBJ_COLLECT);
            if(cob && !strcmp(cob->objarg, itemid))
            {
                int have = itemcount(name, itemid);
                if(have > cob->objcount) have = cob->objcount;
                events::emit(events::EV_QUEST_OBJECTIVE_UPDATED, name, qd->name,
                             qd->qid, have, float(cob->objcount));
                continue;
            }
            if(!stageobj(qs, QOBJ_FETCH)) continue;
            char rolled[64]; int amount = 0;
            if(!repeatableget(name, qd->qid, rolled, sizeof(rolled), &amount)) continue;
            if(strcmp(rolled, itemid)) continue;
            int have = itemcount(name, rolled);
            if(have > amount) have = amount;
            events::emit(events::EV_QUEST_OBJECTIVE_UPDATED, name, qd->name,
                         qd->qid, have, float(amount));
        }
        return true;
    }

    bool removeitem(const char *name, const char *itemid, int count)
    {
        cachedchar *cc = findcached(name);
        int id = finditem(itemid);
        if(!cc || id < 0 || count <= 0) return false;
        std::map<int, int>::iterator it = cc->inv.find(id);
        if(it == cc->inv.end() || it->second < count) return false;
        it->second -= count;
        if(it->second <= 0)
        {
            cc->inv.erase(it);
            int slot = invslotfind(*cc, id);
            if(slot >= 0) cc->invslot[slot] = -1; // the slot stays empty — a gap, ranks never close
        }
        saveinv(name);
        return true;
    }

    int itemcount(const char *name, const char *itemid)
    {
        cachedchar *cc = findcached(name);
        int id = finditem(itemid);
        if(!cc || id < 0) return 0;
        std::map<int, int>::iterator it = cc->inv.find(id);
        return it == cc->inv.end() ? 0 : it->second;
    }

    bool getinventory(const char *name, itemstack *out, int maxout, int &n)
    {
        n = 0;
        cachedchar *cc = findcached(name);
        if(!cc || !out || maxout <= 0) return false;
        // Fixed 48 slots in slot order: position IS the slot, so the
        // GUI indexes 0..47 directly. Empty slots emit item -1 / count
        // 0, and N_RPG_INV serialises all 48 entries (":0;" = empty).
        for(int i = 0; i < BAG_SLOTS && n < maxout; i++)
        {
            int id = cc->invslot[i];
            if(id < 0) { out[n].item = -1; out[n].count = 0; n++; continue; }
            std::map<int, int>::iterator it = cc->inv.find(id);
            if(it == cc->inv.end() || it->second <= 0) { out[n].item = -1; out[n].count = 0; n++; continue; }
            out[n].item = it->first;
            out[n].count = it->second;
            n++;
        }
        return true;
    }

    // Fixed slots (Dec 1, Ed's word): place / swap / stack by SLOT.
    // from/to are slot indices 0..47 — the server resolves them against
    // its own cache and never trusts an item id from the client. False
    // (no state change) when: no cached character, from names an empty
    // slot, to is outside the 48-cell grid, or from == to. Otherwise:
    //  - to empty (any empty cell, including far past the last item):
    //    the item moves there and STAYS there; nothing else moves.
    //    Gaps persist — no clamping, no rank-closing.
    //  - to on a cell holding the SAME item: merge the stacks. This
    //    cannot happen — inv is one entry per item id and invslotfix
    //    enforces one cell per id, and additem folds counts into the
    //    single entry — so the branch is defensive only; the count
    //    already lives totalled in the map. There is no stack cap
    //    anywhere in the game code (additem adds counts unbounded), so
    //    a merge is always full.
    //  - to on a cell holding a DIFFERENT item: swap the two slots;
    //    nothing else moves. The dragged item stays where it was dropped.
    bool moveinv(const char *name, int from, int to)
    {
        cachedchar *cc = findcached(name);
        if(!cc) return false;
        if(from < 0 || from >= BAG_SLOTS) return false;
        if(to < 0 || to >= BAG_SLOTS) return false;
        if(from == to) return false;
        int id = cc->invslot[from];
        if(id < 0) return false; // empty source: nothing to move
        std::map<int, int>::iterator it = cc->inv.find(id);
        if(it == cc->inv.end()) return false; // must own the item at from
        int other = cc->invslot[to];
        if(other < 0)
        {
            // Empty cell: place and stay; the old slot becomes a gap.
            cc->invslot[to] = id;
            cc->invslot[from] = -1;
        }
        else if(other == id)
        {
            // Same item in both cells: merge (defensive only — one cell
            // per id by construction, so just drop the duplicate slot).
            cc->invslot[from] = -1;
        }
        else
        {
            // Different item: swap the two slots; nothing else moves.
            cc->invslot[from] = other;
            cc->invslot[to] = id;
        }
        saveinv(name);
        return true;
    }

    // Reason for the last equipitem class refusal ("" otherwise); read by
    // the server's equip handler so the player sees the specific refusal
    // instead of a generic "cannot equip". Single-threaded game logic, so
    // a static buffer is safe; cleared on every equipitem call.
    static char equipdenybuf[128];
    const char *equipdeny() { return equipdenybuf; }

    // ASCII case-insensitive string equality (no locale dependency).
    static bool classmatch(const char *raw, const char *want)
    {
        if(!raw || !want) return false;
        while(*raw && *want)
        {
            char a = *raw >= 'A' && *raw <= 'Z' ? *raw + 32 : *raw;
            char b = *want >= 'A' && *want <= 'Z' ? *want + 32 : *want;
            if(a != b) return false;
            raw++; want++;
        }
        return *raw == *want;
    }

    // Class of a character for weapon gating (Ed, Oct 29). Stored archetype
    // first; it is empty for newer characters (DB write issue), so fall back
    // to the model dir — the same derivation the starter kit and client
    // ability gating use (ranger_male -> Ranger, wizard_male and
    // sorceress_female -> Magi). False when neither source yields a known
    // class, and the gate then fails closed.
    // Prefix match, case-insensitive: true when raw equals word, or raw
    // starts with word followed by '_'. Used by classfor so outfit model
    // dirs (warrior_female_ranger) still resolve to their class.
    static bool classprefix(const char *raw, const char *word)
    {
        if(!raw || !word) return false;
        while(*word)
        {
            if(!*raw) return false;
            char a = *raw >= 'A' && *raw <= 'Z' ? *raw + 32 : *raw;
            char b = *word >= 'A' && *word <= 'Z' ? *word + 32 : *word;
            if(a != b) return false;
            raw++; word++;
        }
        return *raw == '\0' || *raw == '_';
    }

    // Class from one raw string (archetype or model dir) by PREFIX,
    // case-insensitive. NOTE 129 (.131): the old code stripped only
    // the LAST "_" suffix, so an outfit model dir
    // (warrior_female_ranger, ranger_female, etc.) reduced to
    // "warrior_female" / "ranger_female" — which matches no class, so
    // classfor failed and the character saw the wrong shop (or no
    // class shop at all). Every model dir starts with its class base
    // name (warrior_*, ranger_*, wizard_*, sorceress_*), and a clean
    // archetype ("Warrior") is just the prefix with nothing after it.
    static bool classfromraw(const char *raw, char *out, int max)
    {
        if(!raw || !raw[0]) return false;
        if(classprefix(raw, "ranger")) copystring(out, "Ranger", max);
        else if(classprefix(raw, "warrior")) copystring(out, "Warrior", max);
        else if(classprefix(raw, "magi") || classprefix(raw, "wizard") || classprefix(raw, "sorceress")) copystring(out, "Magi", max);
        else return false;
        return true;
    }

    static bool classfor(const char *name, char *out, int max)
    {
        if(out && max > 0) out[0] = '\0';
        if(!name || !name[0] || !out || max <= 0) return false;
        // Archetype first, but an UNRECOGNIZED archetype (not just an
        // empty one) falls through to the model dir (Dec 18 2026): a
        // stored value that matches no class used to block the model
        // fallback entirely and the character saw no class shop.
        char raw[64]; raw[0] = '\0';
        if(chararchetype(name, raw, sizeof(raw)) && classfromraw(raw, out, max)) return true;
        raw[0] = '\0';
        if(charmodel(name, raw, sizeof(raw)) && classfromraw(raw, out, max)) return true;
        out[0] = '\0';
        return false;
    }

    // Public accessor for the static classfor above (Oct 31, PvP shop):
    // the server's purchase handler needs the same derivation the
    // equip gate uses. Named classforname because a non-static
    // `classfor` would collide with the static one in this file.
    // Archetype first, model-dir fallback; false on unknown class,
    // and the caller must then fail closed.
    bool classforname(const char *name, char *out, int max)
    {
        return classfor(name, out, max);
    }

    // Class weapon mapping (Ed, Oct 29): Warrior = maces, axes, swords;
    // Magi = staffs, wands (orbs are the later off-hand enhancement, not
    // equippable yet, so no class allows "orb" today); Ranger = bows,
    // crossbow. Unknown classes fail closed.
    static bool weaponcatallowed(const char *cls, const char *cat)
    {
        if(!strcmp(cls, "Warrior")) return !strcmp(cat, "mace") || !strcmp(cat, "axe") || !strcmp(cat, "sword");
        if(!strcmp(cls, "Magi")) return !strcmp(cat, "staff") || !strcmp(cat, "wand");
        if(!strcmp(cls, "Ranger")) return !strcmp(cat, "bow") || !strcmp(cat, "crossbow");
        return false;
    }

    // Vendor buy gate (Ed, Nov 13 vendor rule): a vendor sells only
    // items the buyer can use. Mirrors the equip gate above — a classed
    // weapon (weaponcat) must be allowed for the buyer's class, and a
    // classed armor piece (armorclass) must match the buyer's class —
    // same class derivation (classfor: archetype first, model-dir
    // fallback). Unclassed items (rings, necklaces, cape, puglin stick,
    // etc.) are universal and sell to all classes. Unknown buyer class
    // or unknown item fails closed. PvP (ember-price) items are NOT
    // covered here; rpg_buy gates those by pvpclass separately.
    bool buyallowed(const char *name, const char *itemid)
    {
        int id = finditem(itemid);
        if(id < 0) return false;
        const itemdef &def = item(id);
        if(def.type == ITEM_WEAPON && def.weaponcat && def.weaponcat[0])
        {
            char cls[32];
            if(!classfor(name, cls, sizeof(cls)) || !weaponcatallowed(cls, def.weaponcat)) return false;
        }
        else if(def.type == ITEM_ARMOR && def.armorclass && def.armorclass[0])
        {
            char cls[32];
            if(!classfor(name, cls, sizeof(cls)) || strcmp(cls, def.armorclass)) return false;
        }
        return true;
    }

    bool equipitem(const char *name, const char *itemid)
    {
        equipdenybuf[0] = '\0';
        cachedchar *cc = findcached(name);
        int id = finditem(itemid);
        if(!cc || id < 0) return false;
        const itemdef &def = item(id);
        if(def.slot < 0 || def.slot >= SLOT_COUNT) return false; // not equippable
        std::map<int, int>::iterator it = cc->inv.find(id);
        if(it == cc->inv.end() || it->second <= 0) return false; // must own it
        int old = cc->equipped[def.slot];
        if(old == id) return true; // already wearing it
        // Class weapon restriction (Ed, Oct 29): a categorized weapon
        // equips only for its class. Uncategorized weapons (legacy, e.g.
        // the puglin stick) and non-weapons are unaffected. The gate sits
        // after the already-wearing check, so a piece already equipped
        // (e.g. from before this rule, loaded straight from rpg_equipment)
        // is never stripped by a re-equip; only NEW disallowed equips are
        // refused, with equipment and inventory left exactly as they were.
        if(def.type == ITEM_WEAPON && def.weaponcat && def.weaponcat[0])
        {
            char cls[32];
            if(!classfor(name, cls, sizeof(cls)) || !weaponcatallowed(cls, def.weaponcat))
            {
                if(cls[0]) snprintf(equipdenybuf, sizeof(equipdenybuf), "%s cannot use %s.", cls, def.name);
                else copystring(equipdenybuf, "Your class cannot use that weapon.");
                conoutf("rpg: weapon gate: '%s' (%s) refused %s (%s)", name, cls[0] ? cls : "unknown", def.name, def.weaponcat);
                return false;
            }
        }
        // Class armor restriction (Ed, Nov 10, class-armor rule): a classed
        // armor piece equips only for its class. Unclassed armor (rings,
        // necklaces, and ungated pieces) is unaffected. Same placement as
        // the weapon gate: after the already-wearing check, so a piece
        // already equipped is never stripped by a re-equip; only NEW
        // disallowed equips are refused.
        if(def.type == ITEM_ARMOR && def.armorclass && def.armorclass[0])
        {
            char cls[32];
            if(!classfor(name, cls, sizeof(cls)) || strcmp(cls, def.armorclass))
            {
                if(cls[0]) snprintf(equipdenybuf, sizeof(equipdenybuf), "%s cannot wear %s.", cls, def.name);
                else copystring(equipdenybuf, "Your class cannot wear that armor.");
                conoutf("rpg: armor gate: '%s' (%s) refused %s (%s)", name, cls[0] ? cls : "unknown", def.name, def.armorclass);
                return false;
            }
        }
        // take one from the pack...
        it->second--;
        if(it->second <= 0)
        {
            cc->inv.erase(it);
            int slot = invslotfind(*cc, id);
            if(slot >= 0) cc->invslot[slot] = -1; // the slot stays empty — a gap
        }
        // ...and put the previously worn piece back (swap, never delete)
        if(old >= 0)
        {
            bool had = cc->inv.find(old) != cc->inv.end();
            cc->inv[old]++;
            if(!had)
            {
                int slot = invslotfirstfree(*cc);
                if(slot >= 0) cc->invslot[slot] = old; // returned gear takes the first free slot
                // No free slot: the gear stays owned in the map with no
                // display slot; saveinv parks it (ord 1000+) rather than
                // dropping it. Unreachable in normal play — additem
                // refuses a 49th distinct item.
            }
        }
        cc->equipped[def.slot] = id;
        saveinv(name);
        conoutf("rpg: '%s' equips %s (%s)", name, def.name, slotname(def.slot));
        return true;
    }

    bool unequipslot(const char *name, int slot)
    {
        cachedchar *cc = findcached(name);
        if(!cc || slot < 0 || slot >= SLOT_COUNT) return false;
        int old = cc->equipped[slot];
        if(old < 0) return false;
        bool had = cc->inv.find(old) != cc->inv.end();
        cc->inv[old]++;
        if(!had)
        {
            int slot = invslotfirstfree(*cc);
            if(slot >= 0) cc->invslot[slot] = old; // unequipped gear takes the first free slot
            // No free slot: stays owned in the map; saveinv parks it
            // (ord 1000+) rather than dropping it. See equipitem.
        }
        cc->equipped[slot] = -1;
        saveinv(name);
        conoutf("rpg: '%s' unequips %s", name, item(old).name);
        return true;
    }

    int equippeditem(const char *name, int slot)
    {
        cachedchar *cc = findcached(name);
        if(!cc || slot < 0 || slot >= SLOT_COUNT) return -1;
        return cc->equipped[slot];
    }

    int weapondamage(const char *name)
    {
        int id = equippeditem(name, SLOT_MAINHAND);
        return id >= 0 ? item(id).damage : 0;
    }

    int armorvalue(const char *name)
    {
        cachedchar *cc = findcached(name);
        if(!cc) return 0;
        int total = 0;
        loopi(SLOT_COUNT) if(cc->equipped[i] >= 0) total += item(cc->equipped[i]).armor;
        return total;
    }

    // Consume one stackable consumable; returns the heal amount, -1 when unusable.
    int usestack(const char *name, const char *itemid)
    {
        cachedchar *cc = findcached(name);
        int id = finditem(itemid);
        if(!cc || id < 0) return -1;
        const itemdef &def = item(id);
        if(def.type != ITEM_CONSUMABLE || def.heal <= 0) return -1;
        if(!removeitem(name, itemid, 1)) return -1;
        return def.heal;
    }

    // --- crafting Phase 2: timed stat buffs ---
    // Session-bound by design: rows are written through on apply, never
    // touched by death, and deleted on logout (ondisconnect) plus purged
    // on fresh login (onconnect) so an unclean disconnect can never
    // resurrect a prior session's buffs. Expiry is Unix server time, so
    // map changes (including battleground mode changes, which only call
    // savepos + loadnpcs/loadquests) never disturb an active buff.
    int buffmagnitude(int tier)
    {
        static const int mags[5] = { 2, 3, 5, 7, 10 };
        if(tier < 0) tier = 0;
        if(tier > 4) tier = 4;
        return mags[tier];
    }

    static void buffsaverow(const char *name, int attr, int magnitude, int expires)
    {
        if(!db) return;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO rpg_buffs(name, attr, magnitude, expires) VALUES(?1, ?2, ?3, ?4)", -1, &st, NULL) != SQLITE_OK) return;
        sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 2, attr);
        sqlite3_bind_int(st, 3, magnitude);
        sqlite3_bind_int(st, 4, expires);
        stepdone(db, st, "buffsaverow");
        sqlite3_finalize(st);
    }

    bool applybuff(const char *name, int attr, int magnitude, int durationsec)
    {
        if(!db || !name || !name[0] || attr < 0 || attr >= ATTR_COUNT || magnitude <= 0) return false;
        if(!findcached(name)) return false;
        if(durationsec <= 0) durationsec = BUFF_DURATION_SEC;
        int expires = (int)time(NULL) + durationsec;
        buffrow r; r.magnitude = magnitude; r.expires = expires;
        buffcache[std::string(name)][attr] = r;
        buffsaverow(name, attr, magnitude, expires); // write-through (death-safe)
        return true;
    }

    int buffbonus(const char *name, int attr)
    {
        if(!name || !name[0] || attr < 0 || attr >= ATTR_COUNT) return 0;
        std::map<std::string, std::map<int, buffrow> >::iterator it = buffcache.find(std::string(name));
        if(it == buffcache.end()) return 0;
        std::map<int, buffrow>::iterator jt = it->second.find(attr);
        if(jt == it->second.end()) return 0;
        if((int)time(NULL) >= jt->second.expires) return 0; // expired: prune reports it, this only reads
        return jt->second.magnitude;
    }

    // --- crafting Phase 3: persistent gear bonuses ---
    // Post-weighting sum over equipped armor only (weapons never carry
    // gearstat; validation enforces armor-only). Unknown class fails
    // closed to half value via gearweight (see stats.cpp).
    int gearbonus(const char *name, int attr)
    {
        if(!name || !name[0] || attr < 0 || attr >= ATTR_COUNT) return 0;
        cachedchar *cc = findcached(name);
        if(!cc) return 0;
        char cls[32];
        bool haveclass = classfor(name, cls, sizeof(cls));
        int total = 0;
        loopi(SLOT_COUNT) if(cc->equipped[i] >= 0)
        {
            const itemdef &d = item(cc->equipped[i]);
            if(d.gearstat == attr && d.gearbonus > 0)
                total += gearweight(d.gearbonus, attr, haveclass ? cls : "");
        }
        return total;
    }

    int effectiveattr(const char *name, int level, int attr)
    {
        if(attr < 0 || attr >= ATTR_COUNT) return 0;
        return attrscore(level, attr) + gearbonus(name, attr) + buffbonus(name, attr);
    }

    int maxmanafor(const char *name, int level)
    {
        return stat_maxmana(level, gearbonus(name, ATTR_WISDOM) + buffbonus(name, ATTR_WISDOM));
    }

    bool buffactive(const char *name, int attr, int &magnitude, int &secondsleft)
    {
        magnitude = 0; secondsleft = 0;
        if(!name || !name[0] || attr < 0 || attr >= ATTR_COUNT) return false;
        std::map<std::string, std::map<int, buffrow> >::iterator it = buffcache.find(std::string(name));
        if(it == buffcache.end()) return false;
        std::map<int, buffrow>::iterator jt = it->second.find(attr);
        if(jt == it->second.end()) return false;
        int left = jt->second.expires - (int)time(NULL);
        if(left <= 0) return false;
        magnitude = jt->second.magnitude; secondsleft = left;
        return true;
    }

    int buffprune(const char *name, int *expired, int maxexpired)
    {
        if(!name || !name[0]) return 0;
        std::map<std::string, std::map<int, buffrow> >::iterator it = buffcache.find(std::string(name));
        if(it == buffcache.end()) return 0;
        int now = (int)time(NULL), n = 0;
        for(std::map<int, buffrow>::iterator jt = it->second.begin(); jt != it->second.end();)
        {
            if(now >= jt->second.expires)
            {
                if(expired && n < maxexpired) expired[n] = jt->first;
                n++;
                if(db)
                {
                    sqlite3_stmt *st = NULL;
                    if(sqlite3_prepare_v2(db, "DELETE FROM rpg_buffs WHERE name=?1 AND attr=?2", -1, &st, NULL) == SQLITE_OK)
                    {
                        sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
                        sqlite3_bind_int(st, 2, jt->first);
                        stepdone(db, st, "buffprune");
                        sqlite3_finalize(st);
                    }
                }
                it->second.erase(jt++);
            }
            else ++jt;
        }
        return n;
    }

    void clearbuffs(const char *name)
    {
        if(!name || !name[0]) return;
        if(db)
        {
            sqlite3_stmt *st = NULL;
            if(sqlite3_prepare_v2(db, "DELETE FROM rpg_buffs WHERE name=?1", -1, &st, NULL) == SQLITE_OK)
            {
                sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
                stepdone(db, st, "clearbuffs");
                sqlite3_finalize(st);
            }
        }
        buffcache.erase(std::string(name));
    }

    int bufflist(const char *name, int *attrs, int *mags, int *secsleft, int max)
    {
        if(!name || !name[0] || !attrs || !mags || !secsleft || max <= 0) return 0;
        std::map<std::string, std::map<int, buffrow> >::iterator it = buffcache.find(std::string(name));
        if(it == buffcache.end()) return 0;
        int now = (int)time(NULL), n = 0;
        for(std::map<int, buffrow>::iterator jt = it->second.begin(); jt != it->second.end() && n < max; ++jt)
        {
            int left = jt->second.expires - now;
            if(left <= 0) continue;
            attrs[n] = jt->first; mags[n] = jt->second.magnitude; secsleft[n] = left; n++;
        }
        return n;
    }

    const char *equippedvwep(const char *name)
    {
        int id = equippeditem(name, SLOT_MAINHAND);
        if(id < 0) return NULL;
        return item(id).vwep; // NULL when the weapon has no model path
    }

    // Race/class armor attach (Dec 17, Ed approved wiring): race gives
    // the armor GEOMETRY (attach model fitted to the race body), class
    // gives the masked-repaint TEXTURE set. Native combos keep the item
    // attach unchanged. Cross combos (Elf Ranger/Warrior, Human
    // Warrior/Magi, Dwarf Ranger/Magi) render the raceclass attach dir
    // for the slot whenever an armor piece is equipped there, even a
    // stats-only piece (Ranger tunic/pants/helm): the native-race item
    // geometry does not fit the cross body. Human has gentle capsule
    // torso + legs/feet/head shells (Dec 18 Quat Human). Elf
    // shoulder is NULL too (the elf torso attach carries its pauldron).
    // Returns a static buffer; callers send it immediately per slot.
    static const char *raceclassattach(const char *modeldir, int slot)
    {
        const char *combo = NULL;
        bool dwarf = false;
        if(!strcmp(modeldir, "ranger_male_elf") || !strcmp(modeldir, "ranger_female_elf")) combo = "elf-ranger";
        else if(!strcmp(modeldir, "warrior_male_elf") || !strcmp(modeldir, "warrior_female_elf")) combo = "elf-warrior";
        else if(!strcmp(modeldir, "warrior_male_human") || !strcmp(modeldir, "warrior_female_human")) combo = "human-warrior";
        else if(!strcmp(modeldir, "magi_male_human") || !strcmp(modeldir, "magi_female_human")) combo = "human-magi";
        else if(!strcmp(modeldir, "ranger_male_dwarf") || !strcmp(modeldir, "ranger_female_dwarf")) { combo = "dwarf-ranger"; dwarf = true; }
        else if(!strcmp(modeldir, "magi_male_dwarf") || !strcmp(modeldir, "magi_female_dwarf")) { combo = "dwarf-magi"; dwarf = true; }
        if(!combo) return NULL; // native or unknown: item attach as before
        const char *sex = strstr(modeldir, "_female") ? "female" : "male";
        const char *slotname = NULL;
        switch(slot)
        {
            case SLOT_HEAD: slotname = "head"; break;
            case SLOT_TORSO: slotname = "torso"; break; // capsule torso attach (Dec 18)
            case SLOT_LEGS: slotname = "legs"; break;
            case SLOT_FEET: slotname = "feet"; break;
            case SLOT_SHOULDER:
                // Shoulder items resolve to race/sex-fitted geometry in
                // equippedattach below (Dec 18 layering fix); the old
                // suppression (Elf/Human) and dwarf repaint override are
                // gone so the equipped item itself shows on every race.
                return NULL;
            default: return NULL; // cape/offhand/etc: item attach as before
        }
        static char path[160];
        snprintf(path, sizeof(path),
            "playermodels/attachments/armor/raceclass/%s/%s/%s/%s",
            combo, sex, slotname, dwarf ? "02" : "01");
        return path;
    }

    const char *equippedattach(const char *name, int slot)
    {
        // Shoulder items are STAT ONLY (Dec 18, Ed: "Don't add them
        // until we actually fix them. Make it stat only."): the item
        // still equips and gives its stats/tooltip, but no pauldron
        // mesh path is ever sent, so nothing renders on any race,
        // class or sex (same pattern as the cape). The fitted
        // geometry below stays in place for when shoulders are
        // properly fixed and re-enabled.
        if(slot == SLOT_SHOULDER) return NULL;
        // Human head armor is STAT ONLY (Dec 18, Ed: "If that's a
        // weird hood just keep it off"): the CG Human head shell was
        // a head-clone that read as scalp painted class color and
        // hid the hair. No head mesh path is sent for Human combos,
        // so hair always shows; equip/stats/tooltip intact, same
        // pattern as shoulders. Elf hood / Dwarf helm unchanged.
        // Shell geometry stays on disk for a proper hood later.
        if(slot == SLOT_HEAD)
        {
            char modeldir[64]; modeldir[0] = '\0';
            if(charmodel(name, modeldir, sizeof(modeldir)) &&
               (!strcmp(modeldir, "ranger_male") || !strcmp(modeldir, "ranger_female") ||
                strstr(modeldir, "_human")))
                return NULL;
        }
        int id = equippeditem(name, slot);
        if(id < 0) return NULL;
        // Human Magi Classic robe (Dec 23): Human-fitted geometry both
        // sexes. Human Magi is a cross combo, so raceclassattach would
        // override it with the capsule shell; bypass that for these
        // items on Human Magi only. Elf/Dwarf Magi keep their existing
        // native/capsule fallback below (robe does not fit those bodies).
        if(item(id).id && !strncmp(item(id).id, "classic_magi_", 13))
        {
            char modeldir[64]; modeldir[0] = '\0';
            bool humanmagi = charmodel(name, modeldir, sizeof(modeldir)) &&
                (!strcmp(modeldir, "magi_male_human") || !strcmp(modeldir, "magi_female_human"));
            if(!humanmagi)
            {
                const char *rc = modeldir[0] ? raceclassattach(modeldir, slot) : NULL;
                if(rc) return rc;
                // Elf native Magi fallback: existing capsule set.
                static char path[160];
                const char *sex = strstr(modeldir, "_female") || !strcmp(modeldir, "sorceress_female") ? "female" : "male";
                const char *slotname = slot == SLOT_TORSO ? "torso" : slot == SLOT_LEGS ? "legs" : "feet";
                snprintf(path, sizeof(path),
                    "playermodels/attachments/armor/magi/%s/%s/01", sex, slotname);
                return path;
            }
            // Human Magi: fall through to the item attach below.
        }
        else
        {
        // Race/class cross combos: race geometry + class texture set.
        {
            char modeldir[64]; modeldir[0] = '\0';
            if(charmodel(name, modeldir, sizeof(modeldir)) && modeldir[0])
            {
                const char *rc = raceclassattach(modeldir, slot);
                if(rc) return rc[0] ? rc : NULL;
            }
        }
        }
        // Enhanced variants share their base item's attach model: an
        // enhanced piece carries no ss_item_attach of its own.
        const itemdef *def = &item(id);
        if(!def->attach && !def->attach_male && def->enhbase)
        {
            int baseid = finditem(def->enhbase);
            if(baseid >= 0) def = &item(baseid);
        }
        // Male variant (.132, class-based armor): the male Magi cloth set
        // uses magi_male_* models; the female default is magi_*. The
        // character's model dir carries the sex (_male/_female suffix).
        if(def->attach_male)
        {
            char modeldir[64]; modeldir[0] = '\0';
            if(charmodel(name, modeldir, sizeof(modeldir)) && strstr(modeldir, "_male"))
                return def->attach_male;
        }
        // Shoulder layering fit (Dec 18): one rigid shoulder bake cannot
        // sit over the capsule pauldron on Elf, Human and Dwarf alike, so
        // each shoulder variant has fitted geometry per race/sex at
        // attachments/shoulder/<variant>_<race>_<sex> (same texture).
        // Unknown/legacy model dirs keep the base attach.
        if(slot == SLOT_SHOULDER && def->attach && strstr(def->attach, "attachments/shoulder/"))
        {
            char modeldir[64]; modeldir[0] = '\0';
            if(charmodel(name, modeldir, sizeof(modeldir)) && modeldir[0])
            {
                const char *race = NULL;
                if(strstr(modeldir, "_elf") || !strcmp(modeldir, "wizard_male") || !strcmp(modeldir, "sorceress_female")) race = "elf";
                else if(strstr(modeldir, "_human") || !strcmp(modeldir, "ranger_male") || !strcmp(modeldir, "ranger_female")) race = "human";
                else if(strstr(modeldir, "_dwarf")) race = "dwarf";
                if(race)
                {
                    static char shoulderpath[192];
                    snprintf(shoulderpath, sizeof(shoulderpath), "%s_%s_%s",
                        def->attach, race, strstr(modeldir, "_female") ? "female" : "male");
                    return shoulderpath;
                }
            }
        }
        return def->attach; // NULL when the armor piece has no model path
    }

    // --- loot drops v1 (milestone step 4): server-side, session-only ---
    static std::vector<lootdrop> lootdrops;
    static int nextlootidx = 1;

    int spoilloot(int itemid, float x, float y, float z, const char *owner)
    {
        if(itemid < 0 || itemid >= itemcount()) return -1;
        lootdrop d;
        d.idx = nextlootidx++;
        d.item = itemid;
        d.x = x; d.y = y; d.z = z;
        d.born = 0; // server stamps totalmillis via setlootborn
        d.owner[0] = '\0';
        if(owner && owner[0]) copystring(d.owner, owner, sizeof(d.owner));
        lootdrops.push_back(d);
        return d.idx;
    }

    void setlootborn(int idx, int now)
    {
        for(size_t i = 0; i < lootdrops.size(); i++)
            if(lootdrops[i].idx == idx) { lootdrops[i].born = now; break; }
    }

    bool getlootdrops(lootdrop *out, int maxout, int &n)
    {
        n = 0;
        if(!out || maxout <= 0) return false;
        for(size_t i = 0; i < lootdrops.size() && n < maxout; i++)
        {
            out[n] = lootdrops[i];
            n++;
        }
        return true;
    }

    bool takeloot(int idx)
    {
        for(size_t i = 0; i < lootdrops.size(); i++)
            if(lootdrops[i].idx == idx) { lootdrops.erase(lootdrops.begin() + i); return true; }
        return false;
    }

    void updateloot(int now, int *expired, int maxexpired, int &nexpired)
    {
        nexpired = 0;
        for(size_t i = 0; i < lootdrops.size();)
        {
            if(now - lootdrops[i].born >= LOOT_LIFETIME_MS)
            {
                if(nexpired < maxexpired) expired[nexpired++] = lootdrops[i].idx;
                lootdrops.erase(lootdrops.begin() + i);
            }
            else i++;
        }
    }

    // --- client presentation caches (milestone step 4; never authoritative) ---
    static std::map<int, std::string> vwepmap; // clientnum -> model path override
    static int climana = -1, climaxmana = -1;
    static int cllastcd[ABILITY_COUNT];
    static std::map<int, int> clinv;           // item index -> count (player1)
    static std::vector<int> clinvorder;        // item indices in slot order (position == slot, -1 = empty), parallel to clinv (fixed slots, Dec 1)
    static int clequip[SLOT_COUNT];            // item index per slot, -1 = empty
    static std::vector<lootdrop> clloot;       // drops the client knows about

    static bool clinited = false;
    static void initclient()
    {
        if(clinited) return;
        clinited = true;
        loopi(ABILITY_COUNT) cllastcd[i] = -1000000000;
        loopi(SLOT_COUNT) clequip[i] = -1;
    }

    void setvwep(int clientnum, const char *path)
    {
        initclient();
        if(!path || !path[0]) vwepmap.erase(clientnum);
        else vwepmap[clientnum] = path;
    }

    const char *vwepfor(int clientnum)
    {
        initclient();
        std::map<int, std::string>::iterator it = vwepmap.find(clientnum);
        return it == vwepmap.end() ? NULL : it->second.c_str();
    }

    // --- Armor attach map (Nov 10, Ed's "true armor swapping") ---
    // Client-side cache of each client's equipped armor attach models, one
    // map per armor slot (head/torso/legs/feet), filled by N_RPG_ARMOR.
    // Mirrors vwepmap; the render code reads it via armorfor().
    static std::map<int, std::string> armormap[4]; // index 0=head,1=torso,2=legs,3=feet
    static int armorslotidx(int slot)
    {
        if(slot < SLOT_HEAD || slot > SLOT_FEET) return -1;
        return slot - SLOT_HEAD;
    }

    void setarmor(int clientnum, int slot, const char *path)
    {
        initclient();
        int idx = armorslotidx(slot);
        if(idx < 0) return;
        if(!path || !path[0]) armormap[idx].erase(clientnum);
        else armormap[idx][clientnum] = path;
    }

    const char *armorfor(int clientnum, int slot)
    {
        initclient();
        int idx = armorslotidx(slot);
        if(idx < 0) return NULL;
        std::map<int, std::string>::iterator it = armormap[idx].find(clientnum);
        return it == armormap[idx].end() ? NULL : it->second.c_str();
    }

    // --- Cape attach map (Nov 11, Ed's cape rule: no character starts
    // with a cape) --- Client-side cache of each client's equipped cape
    // attach model, filled by N_RPG_ARMOR with slot SLOT_CAPE. Mirrors
    // vwepmap; the render code reads it via capefor() and only renders
    // the cape when a cape is actually equipped.
    static std::map<int, std::string> capemap; // clientnum -> model path

    void setcape(int clientnum, const char *path)
    {
        initclient();
        if(!path || !path[0]) capemap.erase(clientnum);
        else capemap[clientnum] = path;
    }

    const char *capefor(int clientnum)
    {
        initclient();
        std::map<int, std::string>::iterator it = capemap.find(clientnum);
        return it == capemap.end() ? NULL : it->second.c_str();
    }

    // --- Off-hand attach map (Nov 15, Ed: "an off hand") --- Client-side
    // cache of each client's equipped off-hand attach model (Magi orb,
    // Warrior shield), filled by N_RPG_ARMOR with slot SLOT_OFFHAND.
    // Mirrors capemap; the render code reads it via offhandfor() and only
    // renders the off-hand item when one is actually equipped. The tag is
    // tag_offhand — on hand_l for the Magi's orb, but on lowerarm_l (outside
    // of the forearm, at the wrist) for the Warrior's shield (Ed, Nov 29).
    static std::map<int, std::string> offhandmap; // clientnum -> model path

    void setoffhand(int clientnum, const char *path)
    {
        initclient();
        if(!path || !path[0]) offhandmap.erase(clientnum);
        else offhandmap[clientnum] = path;
    }

    const char *offhandfor(int clientnum)
    {
        initclient();
        std::map<int, std::string>::iterator it = offhandmap.find(clientnum);
        return it == offhandmap.end() ? NULL : it->second.c_str();
    }

    // --- Shoulder attach map (Nov 16, Ed: shoulders replace the visible
    // cape) --- Client-side cache of each client's equipped shoulder attach
    // model (pauldron pair), filled by N_RPG_ARMOR with slot SLOT_SHOULDER.
    // Mirrors capemap; the render code reads it via shoulderfor() and only
    // renders the shoulders when a shoulder item is actually equipped. The
    // tag is tag_shoulder on spine_03 in each player model's iqm.cfg.
    static std::map<int, std::string> shouldermap; // clientnum -> model path

    void setshoulder(int clientnum, const char *path)
    {
        initclient();
        if(!path || !path[0]) shouldermap.erase(clientnum);
        else shouldermap[clientnum] = path;
    }

    const char *shoulderfor(int clientnum)
    {
        initclient();
        std::map<int, std::string>::iterator it = shouldermap.find(clientnum);
        return it == shouldermap.end() ? NULL : it->second.c_str();
    }

    // --- Off-hand sheet sync (Note 119, v0.1.130) --- The character sheet
    // reads the off-hand from clequip (filled only by N_RPG_INV), while the
    // world render reads it from offhandmap (filled by N_RPG_ARMOR). The
    // two can diverge: the book rendered in the world while the sheet's
    // Off Hand slot stayed empty. When the local player's off-hand attach
    // arrives, mirror it into clequip by matching the attach path to the
    // item def, so the sheet and the world can never disagree. An empty
    // path clears the slot. Unknown paths leave clequip untouched.
    void setclientoffhand(const char *path)
    {
        initclient();
        if(!path || !path[0]) { clequip[SLOT_OFFHAND] = -1; return; }
        loopi(itemcount())
        {
            const itemdef &d = item(i);
            if(d.attach && !strcmp(d.attach, path) && d.slot == SLOT_OFFHAND)
            {
                clequip[SLOT_OFFHAND] = i;
                return;
            }
        }
    }

    // --- Presentation-cache reset (Nov 15, Note 113 phantom cape) ---
    // The vwep/armor/cape maps are filled only by N_RPG_* messages and
    // are keyed by clientnum, so they survive a character switch: the
    // client keeps rendering the previous character's cape and armor
    // while the sheet (which re-syncs on every open) shows the truth.
    // World entry clears all three maps so the render starts from a
    // clean slate and is refilled only by the server's authoritative
    // state (the server re-sends weapon + armor on every character
    // change). Never authoritative: this only drops stale client state.
    void clearpresentation()
    {
        initclient();
        vwepmap.clear();
        loopi(4) armormap[i].clear();
        capemap.clear();
        offhandmap.clear();
        shouldermap.clear();
    }

    // --- PvP weapon glow registry (Oct 31, Ed's call: ALL PvP weapons share
    // ONE signature glow so players recognize PvP gear from afar). ---
    // The client only ever learns the equipped vwep PATH (N_RPG_VWEP),
    // never the item id, so the glow decision is a path membership test
    // against data/rpg/pvpglow.cfg — no protocol change, no server change.
    // Opt-in for a new PvP weapon = one `pvpglow "path"` line in that file
    // PLUS a tag_tip joint authored at the weapon tip at conversion time.
    static std::vector<std::string> pvpglowpaths;
    static bool pvpglowloaded = false;
    static bool pvpglowlinehandler(const char *cmd, int argc, const char *argv[], std::string &err)
    {
        if(!cmd || strcmp(cmd, "pvpglow") || argc != 1)
        {
            err = "pvpglow.cfg: expected `pvpglow \"vwep/path\"` lines only";
            return false;
        }
        if(argv[0] && argv[0][0]) pvpglowpaths.push_back(argv[0]);
        return true;
    }
    static void loadpvpglow()
    {
        if(pvpglowloaded) return;
        pvpglowloaded = true;
        if(!contentfileexists("data/rpg/pvpglow.cfg")) return; // no PvP weapons yet: glow off
        std::string err;
        if(!parsecontentfile("data/rpg/pvpglow.cfg", pvpglowlinehandler, err))
            conoutf(CON_ERROR, "rpg: pvpglow.cfg rejected (%s) - PvP glow disabled", err.c_str());
    }
    bool vwep_has_pvpglow(const char *path)
    {
        if(!path || !path[0]) return false;
        loadpvpglow();
        for(size_t i = 0; i < pvpglowpaths.size(); i++) if(pvpglowpaths[i] == path) return true;
        return false;
    }

    void setmana(int mana, int maxmana)
    {
        initclient();
        climana = mana; climaxmana = maxmana;
    }

    bool getclientmana(int &mana, int &maxmana)
    {
        initclient();
        if(climana < 0) return false;
        mana = climana; maxmana = climaxmana;
        return true;
    }

    void setcooldown(int ability, int waitms, int now)
    {
        initclient();
        if(ability < 0 || ability >= ABILITY_COUNT) return;
        cllastcd[ability] = now + waitms;
    }

    int cooldownleft(int ability, int now)
    {
        initclient();
        if(ability < 0 || ability >= ABILITY_COUNT) return 0;
        int left = cllastcd[ability] - now;
        return left > 0 ? left : 0;
    }

    static int cllevel = 1, clxp = 0;
    static int clcopper = 0; // client copper cache (from N_RPG_GOLD)
    static int clembers = 0; // client Embers cache (from N_RPG_EMBERS, Oct 31)

    // TEST-ONLY: set client-side XP directly for HUD verification screenshots
    void setclientxp(int xp) { initclient(); clxp = xp; }
    void setclientcopper(int copper) { initclient(); clcopper = copper; }
    int getclientcopper() { initclient(); return clcopper; }
    void setclientembers(int embers) { initclient(); clembers = embers; }
    int getclientembers() { initclient(); return clembers; }
    bool getclientstats(int &level, int &xp)
    {
        initclient();
        level = cllevel; xp = clxp;
        return true;
    }

    // Parse "itemid:count;itemid:count;..." and "slot:itemid;slot:itemid;..."
    void setinv(const char *invstr, const char *equipstr, int level, int xp)
    {
        initclient();
        clinv.clear();
        clinvorder.clear();
        loopi(SLOT_COUNT) clequip[i] = -1;
        cllevel = level; clxp = xp;
        if(invstr && invstr[0])
        {
            const char *p = invstr;
            while(*p)
            {
                char id[64] = ""; int count = 0;
                int n = 0;
                while(*p && *p != ':' && n < 63) { id[n++] = *p++; }
                id[n] = 0;
                if(*p == ':') p++;
                while(*p >= '0' && *p <= '9') { count = count*10 + (*p - '0'); p++; }
                if(*p == ';') p++;
                int idx = finditem(id);
                // Fixed 48-slot wire (Dec 1): the server emits exactly
                // 48 tokens in slot order (":0;" = empty), so the token
                // POSITION is the slot. Record one entry per token — the
                // item id, or -1 for an empty slot — and only put real
                // items in the map. A repeated id keeps its first slot
                // (defensive; the server never emits an item twice).
                if(idx >= 0 && count > 0) clinv[idx] = count;
                clinvorder.push_back(idx >= 0 && count > 0 ? idx : -1);
            }
            // A short wire (an old server, or a truncated sync) pads
            // out with empty slots so position == slot always holds.
            while(clinvorder.size() < BAG_SLOTS) clinvorder.push_back(-1);
        }
        if(equipstr && equipstr[0])
        {
            const char *p = equipstr;
            while(*p)
            {
                int slot = 0;
                while(*p >= '0' && *p <= '9') { slot = slot*10 + (*p - '0'); p++; }
                if(*p == ':') p++;
                char id[64] = ""; int n = 0;
                while(*p && *p != ';' && n < 63) { id[n++] = *p++; }
                id[n] = 0;
                if(*p == ';') p++;
                int idx = finditem(id);
                if(idx >= 0 && slot >= 0 && slot < SLOT_COUNT) clequip[slot] = idx;
            }
        }
    }

    bool getclientinv(itemstack *out, int maxout, int &n, int equipped[SLOT_COUNT])
    {
        initclient();
        n = 0;
        if(!out || maxout <= 0) return false;
        // Fixed slots: one entry per slot, position IS the slot; empty
        // slots emit item -1 / count 0, so the GUI indexes 0..47
        // directly and a gap renders as an empty cell.
        for(size_t i = 0; i < clinvorder.size() && n < maxout; i++)
        {
            int id = clinvorder[i];
            if(id < 0) { out[n].item = -1; out[n].count = 0; n++; continue; }
            std::map<int, int>::iterator it = clinv.find(id);
            if(it == clinv.end() || it->second <= 0) { out[n].item = -1; out[n].count = 0; n++; continue; }
            out[n].item = it->first;
            out[n].count = it->second;
            n++;
        }
        loopi(SLOT_COUNT) equipped[i] = clequip[i];
        return true;
    }

    void setloot(int idx, int itemid, float x, float y, float z)
    {
        initclient();
        for(size_t i = 0; i < clloot.size(); i++)
            if(clloot[i].idx == idx) { clloot[i].item = itemid; clloot[i].x = x; clloot[i].y = y; clloot[i].z = z; return; }
        lootdrop d;
        d.idx = idx; d.item = itemid; d.x = x; d.y = y; d.z = z; d.born = 0;
        clloot.push_back(d);
    }

    void removeloot(int idx)
    {
        initclient();
        for(size_t i = 0; i < clloot.size(); i++)
            if(clloot[i].idx == idx) { clloot.erase(clloot.begin() + i); return; }
    }

    void clearloot()
    {
        initclient();
        clloot.clear();
    }

    bool getclientloot(lootdrop *out, int maxout, int &n)
    {
        initclient();
        n = 0;
        if(!out || maxout <= 0) return false;
        for(size_t i = 0; i < clloot.size() && n < maxout; i++)
        {
            out[n] = clloot[i];
            n++;
        }
        return true;
    }

    // --- mouse & targeting v1: client presentation state (plain data) ---
    static float clcursorx = 640.0f, clcursory = 360.0f;
    static int clhover = RPG_HOVER_DEFAULT;
    static int clselclient = -1;
    static bool clautoattack = false;

    void cursoraccum(int dx, int dy)
    {
        clcursorx += dx; clcursory += dy;
    }
    void cursorget(float &x, float &y) { x = clcursorx; y = clcursory; }
    void cursorset(float x, float y) { clcursorx = x; clcursory = y; }
    void cursorclamp(float &x, float &y, int w, int h)
    {
        if(x < 0) x = 0; if(y < 0) y = 0;
        if(x > w) x = w; if(y > h) y = h;
        clcursorx = x; clcursory = y;
    }
    int hoverstate() { return clhover; }
    void sethoverstate(int s) { clhover = s; }
    static int clnpcsel = -1;
    int selectedtarget() { return clselclient; }
    void selecttarget(int clientnum) { clselclient = clientnum; if(clientnum >= 0) clnpcsel = -1; }
    int selectednpc() { return clnpcsel; }
    void selectnpc(int idx) { clnpcsel = idx; if(idx >= 0) clselclient = -1; }
    bool autoattacking() { return clautoattack; }
    void setautoattack(bool on) { clautoattack = on; }
    void cleartargeting() { clselclient = -1; clnpcsel = -1; clautoattack = false; }

    // RPG radar marker sources. Gathering markers are LIVE (Dec 29):
    // active nodes only, from the N_RPG_GATHERNODE client cache. NPC markers are
    // LIVE (quest chain v1). Quest-mob positions are dynamic, so the HUD
    // enumerates them from AI state filtered by isquestmobtarget() (same
    // pattern as the red hostile pass); questmobmarkers stays 0 by design.
    int npcmarkers(float *out, int maxout)
    {
        int n = 0;
        for(int i = 0; i < npccount() && n < maxout; i++)
        {
            const npcdef *nd = npcat(i);
            if(!nd) continue;
            out[3*n] = nd->x; out[3*n+1] = nd->y; out[3*n+2] = nd->z;
            n++;
        }
        return n;
    }
    int questmobmarkers(float *out, int maxout) { (void)out; (void)maxout; return 0; }
    int gathermarkers(float *out, int maxout)
    {
        int n = 0;
        for(int i = 0; i < gathernodecount() && n < maxout; i++)
        {
            const gathernode *nd = gathernodeat(i);
            int active = 0, charges = 0;
            if(!nd || !gatherstate(i, active, charges) || !active || charges <= 0) continue;
            out[3*n] = nd->x; out[3*n+1] = nd->y; out[3*n+2] = nd->z;
            n++;
        }
        return n;
    }

    // --- quest chain v1: NPCs (editor Phase 1, Oct 24, 2026) ---
    // NPC data moved to data/rpg/npcs_<map>.cfg, parsed by src/rpg/npcs.cpp.
    // npccount()/npcat()/npcindexbyid() are defined there; the hardcoded
    // table lives in npcs.cpp as a fallback ONLY when the data file is
    // missing. See npcs.cpp for the parser, saver, and editor mutations.
    // NPC models are the STATIC peasant variants (npcs/*_peasant_static):
    // same mesh/skins as the animated peasants, but their iqm.cfg registers
    // no anim, so the engine renders the bind pose standing still.

    // --- ambient monster spawns: static table for rpg_01 ---
    // 9 points around the village outskirts — never on the player spawn at
    // (2220,1972) or on Maren at (2228,1980); a new player meets the first
    // imps a short walk out. z is the measured ground height at (x,y).
    // Density: 9 live monsters with a 60s respawn comfortably feeds q1
    // (5 kills) and q2 (8 kills) for 2-10 players sharing the world.
    // Mix: 7 imp rows (the ambient zombie rows became imps on the user's
    // call, Oct 20 - the bestiary imp is the mob new players actually face;
    // questonkill counts any monster kill, so q1/q2 credit is unchanged)
    // and 2 puglin rows at the far west/northwest. The Rotting Champion
    // (quest 3) is NOT in this table and stays a zombie. Types resolve by
    // name in rpg_resolvespawntype.
    // Nov 18 (Ed, .137 playtest): the 3 mountain imp spawns (3200,2400 /
    // 2900,2900 / 2500,3100) were DELETED — the .137 height fix put them on
    // the mountaintops where players cannot reach them, so they are not
    // needed. 12 points -> 9, 10 imps -> 7.
    static const spawndef FALLBACK_SPAWNS[] =
    {
        // v0.1.24: the five southern spawns were on high ground (z 2277-2383)
        // that players cannot reach on foot (Ed: "most of the imps are on
        // top of a mountain"). They are relocated to flat outskirts ground
        // in the east/north fields, clear of the player spawn, NPCs, and
        // existing spawn points. (Dec 8: the old "village ground level"
        // 2116 was wrong for the east-field imp at (2800,2400) — the real
        // ground there is 2051, so its anchor is 2063 = 2051 + eyeheight 12.)
        { "imp"   , 2800.0f, 2400.0f, 2063.0f, "east field" }, // Dec 8: was 2116, 65u above the real ground (2051) — the imp fell and the Z safety net rescued it forever, and Flamestrike aimed at its feetpos() spawned 53u in the sky
        { "imp"   , 1300.0f, 2050.0f, 2192.0f, "west forest edge" }, // Nov 18: was 2180, feet 8u inside terrain -> fell through and died every ~64s
        { "puglin", 1120.0f, 2420.0f, 2191.0f, "west forest" }, // Nov 18: was 2181, feet 6u embedded (lived, but on the edge)
        { "imp"   , 1480.0f, 2520.0f, 2192.0f, "west forest edge north" }, // Nov 18: was 2180, feet 8u embedded
        { "imp",    3080.0f, 2280.0f, 2124.0f, "east clearing" }, // Oct 21: z was 2188, imp fell 68u through terrain (invisible). Nov 18: 2111 still left feet 8.6u embedded -> fell and died every ~64s
        { "imp",    3050.0f, 2600.0f, 2128.0f, "east homesteads" }, // Nov 18: was 2116, feet 8u embedded -> fell and died every ~64s
        { "imp"   , 2200.0f, 3350.0f, 2128.0f, "north road" }, // Nov 18: was 2116, feet 8u embedded -> fell and died every ~64s
        { "puglin", 1800.0f, 3600.0f, 2191.0f, "northwest treeline" }, // Nov 18: was 2180, feet 7u embedded (lived, but on the edge)
        { "imp"   , 2000.0f, 3000.0f, 2124.0f, "northwest field" }, // Nov 18: was 2116, feet 4u embedded (lived, but on the edge)
        // Forest Giants (Nov 17, Ed): 4 in the clearing just outside the
        // village, reached by a cave path. GPS from Ed's playtest (Notes
        // 168-171) put his eye at z 2191 = ground 2176 + player eyeheight,
        // and the .ogz octree top at all four anchors is flat 2176
        // (measured Dec 13). The Dec 7 anchor 2176 buried the giants:
        // eye 2178, feet 2128, 48u inside the solid clearing terrain, so
        // they sank/fell through and were invisible. z = 2224, so the
        // spawn (z + 2) lands the eye at 2226 with feet on the ground.
        // Level 14, so the
        // stock AI hunts on sight (AGGRESSIVE, Ed's call) - rpgthink only
        // runs for level <= 10. They respawn on the 60s ambient timer like
        // the other mobs; quest 12 (Corvin) needs 3 giant kills.
        { "forest giant", 1419.0f, 3554.0f, 2224.0f, "giant clearing 1" },
        { "forest giant", 1568.0f, 3764.0f, 2224.0f, "giant clearing 2" },
        { "forest giant", 1715.0f, 3765.0f, 2224.0f, "giant clearing 3" },
        { "forest giant", 1719.0f, 3634.0f, 2224.0f, "giant clearing 4" },
    };
    static const int FALLBACK_SPAWN_COUNT = sizeof(FALLBACK_SPAWNS)/sizeof(FALLBACK_SPAWNS[0]);

    // Runtime table: cfg-loaded when a spawns_<map>.cfg parses, else the
    // fallback above. Before any loadspawns() call the table reads as the
    // fallback, so early spawnpointcount() calls (model preload) match the
    // old always-available behaviour exactly.
    static spawndef loaded_spawns[MAXSPAWNS];
    static int nloaded_spawns = 0;
    static char loaded_spawn_map[128] = "";
    static bool spawns_loaded = false;

    int spawnpointcount() { return spawns_loaded ? nloaded_spawns : FALLBACK_SPAWN_COUNT; }
    const spawndef *spawnpoint(int i)
    {
        if(spawns_loaded) return (i >= 0 && i < nloaded_spawns) ? &loaded_spawns[i] : NULL;
        return (i >= 0 && i < FALLBACK_SPAWN_COUNT) ? &FALLBACK_SPAWNS[i] : NULL;
    }

    // ---- spawn content (same pattern as npcs.cpp) ----
    struct sparse
    {
        int errors;
        sparse() : errors(0) {}
    };
    static sparse SP;

    static bool sline(const char *cmd, int argc, const char *argv[], std::string &err)
    {
        #define SERR(...) do { \
            char _b[256]; formatstring(_b)(__VA_ARGS__); \
            err = _b; SP.errors++; return false; } while(0)
        if(!strcmp(cmd, "ss_spawn"))
        {
            if(argc != 5) SERR("ss_spawn takes 5 args (type x y z area)");
            if(nloaded_spawns >= MAXSPAWNS) SERR("too many spawns (max %d)", MAXSPAWNS);
            if(!argv[0][0]) SERR("ss_spawn: empty type");
            if(!argv[4][0]) SERR("ss_spawn: empty area");
            spawndef &sd = loaded_spawns[nloaded_spawns];
            memset(&sd, 0, sizeof(sd));
            copystring(sd.type, argv[0], sizeof(sd.type));
            sd.x = (float)atof(argv[1]);
            sd.y = (float)atof(argv[2]);
            sd.z = (float)atof(argv[3]);
            copystring(sd.area, argv[4], sizeof(sd.area));
            nloaded_spawns++;
            return true;
        }
        SERR("unknown spawn directive '%s'", cmd);
        #undef SERR
    }

    bool loadspawns(const char *mapname)
    {
        if(!mapname || !mapname[0]) return false;
        // Already loaded for this map: no-op (a failed parse never restores
        // the previous map's table).
        if(spawns_loaded && !strcmp(loaded_spawn_map, mapname)) return nloaded_spawns > 0;
        bool isrpgworld = !strcmp(mapname, "rpg_01");
        defformatstring(path)("data/rpg/spawns_%s.cfg", mapname);
        nloaded_spawns = 0;
        if(!contentfileexists(path))
        {
            if(isrpgworld)
            {
                conoutf("rpg: spawns: %s missing - using hardcoded fallback spawns", path);
                for(int i = 0; i < FALLBACK_SPAWN_COUNT; i++) loaded_spawns[i] = FALLBACK_SPAWNS[i];
                nloaded_spawns = FALLBACK_SPAWN_COUNT;
            }
            else conoutf("rpg: spawns: %s missing - no spawns on this map", path);
            copystring(loaded_spawn_map, mapname, sizeof(loaded_spawn_map));
            spawns_loaded = true;
            return false;
        }
        SP = sparse();
        std::string err;
        if(!parsecontentfile(path, sline, err))
        {
            conoutf("rpg: spawns: %s parse failed (%s) - %s", path, err.c_str(), isrpgworld ? "using fallback spawns" : "no spawns on this map");
            if(isrpgworld)
            {
                for(int i = 0; i < FALLBACK_SPAWN_COUNT; i++) loaded_spawns[i] = FALLBACK_SPAWNS[i];
                nloaded_spawns = FALLBACK_SPAWN_COUNT;
            }
            copystring(loaded_spawn_map, mapname, sizeof(loaded_spawn_map));
            spawns_loaded = true;
            return false;
        }
        if(isrpgworld && nloaded_spawns == 0)
        {
            conoutf("rpg: spawns: %s parsed zero spawns - using fallback spawns", path);
            for(int i = 0; i < FALLBACK_SPAWN_COUNT; i++) loaded_spawns[i] = FALLBACK_SPAWNS[i];
            nloaded_spawns = FALLBACK_SPAWN_COUNT;
            copystring(loaded_spawn_map, mapname, sizeof(loaded_spawn_map));
            spawns_loaded = true;
            return false;
        }
        copystring(loaded_spawn_map, mapname, sizeof(loaded_spawn_map));
        spawns_loaded = true;
        conoutf("rpg: spawns: %d points loaded from %s", nloaded_spawns, path);
        for(int i = 0; i < nloaded_spawns; i++)
            conoutf("rpg: spawns: %d: '%s' at (%.0f, %.0f, %.0f) %s", i, loaded_spawns[i].type, loaded_spawns[i].x, loaded_spawns[i].y, loaded_spawns[i].z, loaded_spawns[i].area);
        return true;
    }

    // Editor (Dec 3, 2026): move a spawn point in memory (the 3D gizmo
    // calls this per drag step) + write the spawns file back (spawn_save).
    // Mirrors npc_move / savenpcs in npcs.cpp. The live mob is server-owned
    // and re-anchors to the moved point on respawn; the editor moves the
    // configured point, which is what persists.
    bool spawn_move(int idx, float x, float y, float z)
    {
        if(idx < 0 || idx >= nloaded_spawns) return false;
        loaded_spawns[idx].x = x; loaded_spawns[idx].y = y; loaded_spawns[idx].z = z;
        return true;
    }

    bool savespawns(const char *mapname)
    {
        if(!mapname || !mapname[0]) mapname = loaded_spawn_map;
        if(!mapname || !mapname[0]) { conoutf("rpg: spawns: savespawns: no map name"); return false; }
        defformatstring(path)("data/rpg/spawns_%s.cfg", mapname);
        FILE *f = fopen(path, "wb");
        if(!f) { conoutf("rpg: spawns: cannot write %s", path); return false; }
        fprintf(f, "// Shattered Shield spawn content - written by the in-editor gizmo (spawn_save).\n");
        fprintf(f, "// Spawn points for %s. One ss_spawn line per point: type, x, y, z, area label.\n", mapname);
        fprintf(f, "// Hand-editable: the game reloads this file on map change.\n\n");
        loopi(nloaded_spawns)
        {
            const spawndef &sd = loaded_spawns[i];
            fprintf(f, "ss_spawn \"%s\" %.1f %.1f %.1f \"%s\"\n", sd.type, sd.x, sd.y, sd.z, sd.area);
        }
        fclose(f);
        copystring(loaded_spawn_map, mapname, sizeof(loaded_spawn_map));
        conoutf("rpg: spawns: saved %d spawn points to %s", nloaded_spawns, path);
        return true;
    }

    // Quest engine v2: quest definitions are content now (data/rpg/quests.cfg,
    // parsed by loadquests() in quests.cpp). validquest() is the single range
    // test every quest guard uses: true exactly when a quest def exists.
    bool validquest(int qid)
    {
        return questdefbyid(qid) != NULL;
    }

    // Champion display name (also the radar/client match string).
    static const char *CHAMPION_NAME = "Rotting Champion";

    // --- quest engine v2: persistence rpg_quests(name, quest, state, kills) ---
    // `state` is now a stage integer: 0 = never started, 1..N in progress,
    // finalstage = done. (The column keeps its v1 name; no migration needed.)
    void repeatablesetcooldown(const char *name, int qid); // fwd (defined below)
    // First objective of a type in a stage (multi-objective stages).
    static const questobjective *stageobj(const queststage *qs, int type)
    {
        if(!qs) return NULL;
        loopi((int)qs->objectives.size()) if(qs->objectives[i].objtype == type) return &qs->objectives[i];
        return NULL;
    }
    static bool questhasbgwinall(const questdef *qd)
    {
        loopi((int)qd->stages.size()) if(stageobj(&qd->stages[i], QOBJ_BGWINALL)) return true;
        return false;
    }
    // Dialogue turn-in atomicity (Dec 29 audit): one response's
    // actions run in a single transaction, so a crash or a failed
    // action cannot half-grant a reward (items taken, xp missing,
    // quest still active). Nested begins are no-ops via sqlite.
    void dbtxn_begin()    { if(db) sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL); }
    void dbtxn_commit()   { if(db) sqlite3_exec(db, "COMMIT", NULL, NULL, NULL); }
    void dbtxn_rollback() { if(db) sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL); }
    bool repeatableget(const char *name, int qid, char *item, int itemlen, int *amount); // fwd
    static void questcacheload(const char *name)
    {
        questcache[std::string(name)].clear();
        if(!db || !name || !name[0]) return;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "SELECT quest, state, kills FROM rpg_quests WHERE name=?1", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
            while(sqlite3_step(st) == SQLITE_ROW)
            {
                int q = sqlite3_column_int(st, 0);
                qrow r; r.state = sqlite3_column_int(st, 1); r.kills = sqlite3_column_int(st, 2);
                if(validquest(q)) questcache[std::string(name)][q] = r;
            }
            sqlite3_finalize(st);
        }
    }

    static void questsave(const char *name, int qid)
    {
        if(!db || !name || !name[0]) return;
        std::map<int, qrow> &m = questcache[std::string(name)];
        std::map<int, qrow>::iterator it = m.find(qid);
        if(it == m.end()) return;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "INSERT INTO rpg_quests(name, quest, state, kills, updated_at) VALUES(?1, ?2, ?3, ?4, strftime('%s','now')) "
                                   "ON CONFLICT(name, quest) DO UPDATE SET state=?3, kills=?4, updated_at=strftime('%s','now')", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(st, 2, qid);
            sqlite3_bind_int(st, 3, it->second.state);
            sqlite3_bind_int(st, 4, it->second.kills);
            stepdone(db, st, "questsave");
            sqlite3_finalize(st);
        }
    }

    int queststate(const char *name, int qid)
    {
        if(!name || !name[0] || !validquest(qid)) return 0;
        std::map<int, qrow> &m = questcache[std::string(name)];
        std::map<int, qrow>::iterator it = m.find(qid);
        return it == m.end() ? 0 : it->second.state; // no row = never started = stage 0
    }

    int questkills(const char *name, int qid)
    {
        if(!name || !name[0] || !validquest(qid)) return 0;
        std::map<int, qrow> &m = questcache[std::string(name)];
        std::map<int, qrow>::iterator it = m.find(qid);
        return it == m.end() ? 0 : it->second.kills;
    }

    void questsetstage(const char *name, int qid, int stage)
    {
        if(!name || !name[0] || !validquest(qid)) return;
        const questdef *qd = questdefbyid(qid);
        if(!qd || stage < 0 || stage > qd->finalstage) return;
        int oldstage = queststate(name, qid);
        qrow r; r.state = stage; r.kills = 0;
        questcache[std::string(name)][qid] = r;
        questsave(name, qid);
        if(db && oldstage == 0 && stage > 0 && stage < qd->finalstage)
            { char *err = NULL; defformatstring(sql)("UPDATE rpg_quests SET accepted_at=strftime('%%s','now') WHERE name='%s' AND quest=%d", name, qid); sqlite3_exec(db, sql, NULL, NULL, &err); sqlite3_free(err); }
        if(db && stage == qd->finalstage)
            { char *err = NULL; defformatstring(sql)("UPDATE rpg_quests SET completed_at=strftime('%%s','now') WHERE name='%s' AND quest=%d", name, qid); sqlite3_exec(db, sql, NULL, NULL, &err); sqlite3_free(err); }
        // Repeatable turn-in: setting the stage back to 0 stamps the cooldown.
        if(stage == 0 && qd->repeatsec > 0) repeatablesetcooldown(name, qid);
        // Call to Arms turn-in consumption: a BGWINALL quest reset to 0 drops
        // its mode records, so a repeated attempt starts clean. (Stale rows
        // between turn-in and re-accept are invisible anyway: questprogress
        // returns 0/0 when the stage is 0 or finalstage.)
        if(stage == 0)
        {
            if(questhasbgwinall(qd)) bgclearmodewins(name);
        }
        // Quest lifecycle events (Dec 11), beside EV_QUEST_COMPLETED:
        // 0 -> stage is the accept (every accept path funnels through
        // here); a mid-quest stage advance is an objective change.
        // Turn-in (stage == finalstage) and resets to 0 emit neither:
        // completion has its own event, abandon/reset is silent here.
        if(oldstage == 0 && stage > 0 && stage < qd->finalstage)
            events::emit(events::EV_QUEST_ACCEPTED, name, qd->name, qid, stage);
        else if(oldstage > 0 && stage > oldstage && stage < qd->finalstage)
        {
            int have = 0, need = 0;
            questprogress(name, qid, have, need);
            events::emit(events::EV_QUEST_OBJECTIVE_UPDATED, name, qd->name,
                         qid, have, float(need));
        }
    }

    // --- Call to Arms mode-win rows (see rpg.h) ---
    void bgrecordmodewin(const char *name, const char *mode)
    {
        if(!db || !name || !name[0] || !mode || !mode[0]) return;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO rpg_bgmodewins(name, mode) VALUES(?1, ?2)", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 2, mode, -1, SQLITE_TRANSIENT);
            stepdone(db, st, "bgrecordmodewin");
            sqlite3_finalize(st);
        }
    }

    int bgmodewincount(const char *name)
    {
        if(!db || !name || !name[0]) return 0;
        sqlite3_stmt *st = NULL;
        int n = 0;
        if(sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM rpg_bgmodewins WHERE name=?1", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
            if(sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int(st, 0);
            sqlite3_finalize(st);
        }
        return n;
    }

    void bgclearmodewins(const char *name)
    {
        if(!db || !name || !name[0]) return;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "DELETE FROM rpg_bgmodewins WHERE name=?1", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
            stepdone(db, st, "bgclearmodewins");
            sqlite3_finalize(st);
        }
    }

    void questaddprogress(const char *name, int qid, int n)
    {
        if(!name || !name[0] || !validquest(qid) || n <= 0) return;
        const questdef *qd = questdefbyid(qid);
        std::map<int, qrow> &m = questcache[std::string(name)];
        std::map<int, qrow>::iterator it = m.find(qid);
        if(it == m.end()) return;
        const queststage *qs = queststageof(qd, it->second.state);
        // Kill-like stages share the kills counter: monster kills (KILL),
        // battleground kills (BGKILL), battleground wins (BGWIN, count 1),
        // gathering yields (GATHER, Dec 29).
        const questobjective *cob = NULL;
        if(qs) loopi((int)qs->objectives.size())
        {
            int t = qs->objectives[i].objtype;
            if(t == QOBJ_KILL || t == QOBJ_BGKILL || t == QOBJ_BGWIN || t == QOBJ_GATHER) cob = &qs->objectives[i];
        }
        if(!cob) return;
        it->second.kills += n;
        if(cob->objcount > 0 && it->second.kills > cob->objcount) it->second.kills = cob->objcount; // Dec 27: no 6/5, 9/8 overcount
        questsave(name, qid);
        events::emit(events::EV_QUEST_OBJECTIVE_UPDATED, name, qd->name,
                     qid, it->second.kills, float(cob->objcount));
    }

    bool questiscomplete(const char *name, int qid)
    {
        const questdef *qd = questdefbyid(qid);
        if(!qd) return false;
        return queststate(name, qid) == qd->finalstage;
    }

    void questprogress(const char *name, int qid, int &have, int &need)
    {
        // Aggregate have/need across the stage's objectives (each
        // capped at its own need): the single pair the sync, tracker
        // and journal display. Per-objective text is built separately.
        have = 0; need = 0;
        const questdef *qd = questdefbyid(qid);
        if(!qd) return;
        const queststage *qs = queststageof(qd, queststate(name, qid));
        if(!qs) return;
        loopi((int)qs->objectives.size())
        {
            const questobjective &ob = qs->objectives[i];
            int h = 0, n = 0;
            switch(ob.objtype)
            {
                case QOBJ_KILL: case QOBJ_BGKILL: case QOBJ_BGWIN: case QOBJ_GATHER:
                    h = questkills(name, qid); n = ob.objcount; break;
                case QOBJ_BGWINALL:
                    h = bgmodewincount(name); n = ob.objcount; break;
                case QOBJ_COLLECT:
                    h = itemcount(name, ob.objarg); n = ob.objcount; break;
                case QOBJ_FETCH:
                {
                    char item[64]; int amount = 0;
                    if(repeatableget(name, qid, item, sizeof(item), &amount))
                    { h = itemcount(name, item); n = amount; }
                    break;
                }
                default: break; // talk/none: no counter
            }
            if(n > 0) { if(h > n) h = n; have += h; need += n; }
        }
    }

    bool questabandon(const char *name, int qid)
    {
        if(!name || !name[0] || !validquest(qid)) return false;
        const questdef *qd = questdefbyid(qid);
        int st = queststate(name, qid);
        if(!qd || st <= 0 || st == qd->finalstage) return false;
        // Deliberately NOT questsetstage(name, qid, 0): that stamps
        // the repeatable cooldown (turn-in semantics). Abandon keeps
        // the cooldown clock and the rolled fetch item untouched, so
        // the quest is re-offerable at once but cannot be re-rolled.
        qrow r; r.state = 0; r.kills = 0;
        questcache[std::string(name)][qid] = r;
        questsave(name, qid);
        if(questhasbgwinall(qd)) bgclearmodewins(name);
        return true;
    }

    // --- crafting recipes (Phase 1): discovered-recipe rows, direct SQL
    // (no cache: a character discovers a handful of recipes per session,
    // so a cache would buy nothing and add a lifecycle to get wrong).
    bool recipediscovered(const char *name, const char *key)
    {
        if(!db || !name || !name[0] || !key || !key[0]) return false;
        sqlite3_stmt *st = NULL;
        bool found = false;
        if(sqlite3_prepare_v2(db, "SELECT 1 FROM rpg_recipes WHERE name=?1 AND recipe=?2", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 2, key, -1, SQLITE_TRANSIENT);
            found = sqlite3_step(st) == SQLITE_ROW;
            sqlite3_finalize(st);
        }
        return found;
    }

    void discoverrecipe(const char *name, const char *key)
    {
        if(!db || !name || !name[0] || !key || !key[0]) return;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO rpg_recipes(name, recipe) VALUES(?1, ?2)", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 2, key, -1, SQLITE_TRANSIENT);
            stepdone(db, st, "discoverrecipe");
            sqlite3_finalize(st);
        }
    }

    int recipelist(const char *name, char keys[][256], int maxkeys)
    {
        if(!db || !name || !name[0] || !keys || maxkeys <= 0) return 0;
        sqlite3_stmt *st = NULL;
        int n = 0;
        if(sqlite3_prepare_v2(db, "SELECT recipe FROM rpg_recipes WHERE name=?1 ORDER BY rowid", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
            while(n < maxkeys && sqlite3_step(st) == SQLITE_ROW)
            {
                const unsigned char *t = sqlite3_column_text(st, 0);
                if(t) copystring(keys[n], (const char *)t, 256);
                else keys[n][0] = '\0';
                n++;
            }
            sqlite3_finalize(st);
        }
        return n;
    }

    // Champion tracking (server session state).
    // Server stability step 2 (Nov 28): (clientnum, generation) binding,
    // same shape as the ambient fix — a recycled bot slot can no longer
    // inherit the champion's engagement, leash or quest credit.
    static int champion_clientnum = -1;
    static int champion_generation = 0;
    void setchampioncn(int cn, int gen) { champion_clientnum = cn; champion_generation = gen; }
    int championcn() { return champion_clientnum; }
    int championgen() { return champion_generation; }
    void clearchampioncn() { champion_clientnum = -1; champion_generation = 0; }

    // --- repeatables: rpg_repeatables(name, quest, item, amount, readyat) ---
    // One row per (character, quest): the rolled fetch item/amount and the
    // earliest re-accept time (unix). Additive table; server-side only.
    // (rprow + rpcache are declared at the top of the namespace.)
    static void rpcacheload(const char *name)
    {
        rpcache[std::string(name)].clear();
        if(!db || !name || !name[0]) return;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "SELECT quest, item, amount, readyat FROM rpg_repeatables WHERE name=?1", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
            while(sqlite3_step(st) == SQLITE_ROW)
            {
                int q = sqlite3_column_int(st, 0);
                if(!validquest(q)) continue;
                rprow r;
                copystring(r.item, (const char *)sqlite3_column_text(st, 1), sizeof(r.item));
                r.amount = sqlite3_column_int(st, 2);
                r.readyat = sqlite3_column_int(st, 3);
                rpcache[std::string(name)][q] = r;
            }
            sqlite3_finalize(st);
        }
    }
    // Quest-save load-drop fix: re-read quest + repeatable rows after quest
    // definitions become available (see reloadquestcaches in rpg.h). Both
    // loaders clear first, so a stale empty cache is replaced, not merged.
    void reloadquestcaches(const char *name)
    {
        questcacheload(name);
        rpcacheload(name);
    }
    static void rpsave(const char *name, int qid)
    {
        if(!db || !name || !name[0]) return;
        std::map<int, rprow> &m = rpcache[std::string(name)];
        std::map<int, rprow>::iterator it = m.find(qid);
        if(it == m.end()) return;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO rpg_repeatables(name, quest, item, amount, readyat) VALUES(?1, ?2, ?3, ?4, ?5)", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(st, 2, qid);
            sqlite3_bind_text(st, 3, it->second.item, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(st, 4, it->second.amount);
            sqlite3_bind_int(st, 5, it->second.readyat);
            stepdone(db, st, "rpsave");
            sqlite3_finalize(st);
        }
    }

    bool repeatableready(const char *name, int qid)
    {
        const questdef *qd = questdefbyid(qid);
        if(!qd || qd->repeatsec <= 0) return false;
        std::map<int, rprow> &m = rpcache[std::string(name)];
        std::map<int, rprow>::iterator it = m.find(qid);
        if(it == m.end()) return true; // never rolled: ready
        return (int)time(NULL) >= it->second.readyat;
    }

    bool repeatableroll(const char *name, int qid)
    {
        const questdef *qd = questdefbyid(qid);
        // DIAGNOSTIC ONLY (v0.1.128, Maren crash): log the fetch roll.
        diaglog("rpg: dlgdiag: repeatableroll qid %d qd %s npool %d poolmin %d poolmax %d",
                qid, qd ? "ok" : "NULL", qd ? (int)qd->pool.size() : -1, qd ? qd->poolmin : -1, qd ? qd->poolmax : -1);
        if(!qd || qd->pool.empty() || qd->poolmax < qd->poolmin) return false;
        // Abandon + re-accept must not re-roll the fetch (Dec 11): a
        // roll that was never turned in (readyat still 0) is kept.
        // Turn-in stamps readyat via repeatablesetcooldown, so the
        // first accept after a completed cooldown rolls fresh.
        {
            std::map<int, rprow> &m = rpcache[std::string(name)];
            std::map<int, rprow>::iterator it = m.find(qid);
            if(it != m.end() && it->second.readyat == 0 && it->second.item[0])
                return true;
        }
        rprow r;
        copystring(r.item, qd->pool[rnd((int)qd->pool.size())].data(), sizeof(r.item));
        r.amount = qd->poolmin + rnd(qd->poolmax - qd->poolmin + 1);
        r.readyat = 0;
        diaglog("rpg: dlgdiag: repeatableroll qid %d rolled '%s' x%d", qid, r.item, r.amount);
        rpcache[std::string(name)][qid] = r;
        rpsave(name, qid);
        return true;
    }

    bool repeatableget(const char *name, int qid, char *item, int itemlen, int *amount)
    {
        if(!name || !name[0] || !item || itemlen <= 0) return false;
        std::map<int, rprow> &m = rpcache[std::string(name)];
        std::map<int, rprow>::iterator it = m.find(qid);
        if(it == m.end()) return false;
        copystring(item, it->second.item, itemlen);
        if(amount) *amount = it->second.amount;
        return true;
    }

    void repeatablesetcooldown(const char *name, int qid)
    {
        const questdef *qd = questdefbyid(qid);
        if(!qd || qd->repeatsec <= 0) return;
        rprow &r = rpcache[std::string(name)][qid];
        r.readyat = (int)time(NULL) + qd->repeatsec;
        rpsave(name, qid);
    }

    // Server kill-path hook (generalized v2). Counts a kill toward EVERY
    // active quest whose current stage has a matching kill objective:
    // "any" matches any monster, "champion" matches only the tracked
    // champion clientnum, otherwise the victim's class name must start with
    // the objective class. Appends counted qids (up to maxcounted) and
    // returns how many quests counted it.
    int questonkill(const char *name, const char *victimclass, int targetclientnum,
                    bool ismonster, int *counted, int maxcounted, int targetgeneration)
    {
        int n = 0;
        if(!name || !name[0] || !ismonster || !counted || maxcounted <= 0) return 0;
        int nq = questdefcount();
        loopi(nq)
        {
            const questdef *qd = questdefbyindex(i);
            const queststage *qs = queststageof(qd, queststate(name, qd->qid));
            const questobjective *ob = stageobj(qs, QOBJ_KILL);
            if(!ob) continue;
            bool match = false;
            if(!strcmp(ob->objarg, "any")) match = true;
            else if(!strcmp(ob->objarg, "champion")) match = (targetclientnum == championcn() && (targetgeneration < 0 || targetgeneration == championgen()));
            else if(victimclass && victimclass[0])
                match = !strncmp(victimclass, ob->objarg, strlen(ob->objarg));
            if(!match) continue;
            questaddprogress(name, qd->qid, 1);
            if(!strcmp(ob->objarg, "champion")) clearchampioncn(); // champion dead; stop tracking
            if(n < maxcounted) counted[n] = qd->qid;
            n++;
        }
        return n;
    }

    // --- Call to Arms battleground hooks (see rpg.h) ---
    // Deliberately separate from questonkill: questonkill is monster-gated
    // (returns 0 when !ismonster) and RPG-map-scoped, so it can never see
    // battleground player kills. The caller gates on game time, human actor,
    // and enemy/winning-team exactly like the Embers grants; these functions
    // only decide WHICH active quests the event counts toward.
    int questonbgkill(const char *name, int *counted, int maxcounted)
    {
        int n = 0;
        if(!name || !name[0] || !counted || maxcounted <= 0) return 0;
        int nq = questdefcount();
        loopi(nq)
        {
            const questdef *qd = questdefbyindex(i);
            const queststage *qs = queststageof(qd, queststate(name, qd->qid));
            if(!stageobj(qs, QOBJ_BGKILL)) continue;
            questaddprogress(name, qd->qid, 1);
            if(n < maxcounted) counted[n] = qd->qid;
            n++;
        }
        return n;
    }

    int questonbgwin(const char *name, const char *mode, int *counted, int maxcounted)
    {
        int n = 0;
        if(!name || !name[0] || !mode || !mode[0] || !counted || maxcounted <= 0) return 0;
        int nq = questdefcount();
        loopi(nq)
        {
            const questdef *qd = questdefbyindex(i);
            const queststage *qs = queststageof(qd, queststate(name, qd->qid));
            if(!qs) continue;
            const questobjective *wob = stageobj(qs, QOBJ_BGWIN);
            const questobjective *aob = stageobj(qs, QOBJ_BGWINALL);
            if(wob)
            {
                // "any" matches every mode; otherwise the won mode must match.
                if(strcmp(wob->objarg, "any") && strcmp(wob->objarg, mode)) continue;
                questaddprogress(name, qd->qid, 1);
                if(n < maxcounted) counted[n] = qd->qid;
                n++;
            }
            else if(aob)
            {
                // Only a NEW mode for this character counts as progress.
                int before = bgmodewincount(name);
                bgrecordmodewin(name, mode);
                if(bgmodewincount(name) > before)
                {
                    events::emit(events::EV_QUEST_OBJECTIVE_UPDATED, name,
                                 qd->name, qd->qid, bgmodewincount(name),
                                 float(aob->objcount));
                    if(n < maxcounted) counted[n] = qd->qid;
                    n++;
                }
            }
        }
        return n;
    }



    // Gathering yield hook (Dec 29, mining): counts granted items toward
    // active gather objectives with an exact item match. Deliberately
    // yield-based, not bag-based: bought/traded ore never advances the
    // smith's mine-5-copper quest, and spending the ore afterwards does
    // not un-advance it.
    int questongather(const char *name, const char *itemid, int count, int *counted, int maxcounted)
    {
        int n = 0;
        if(!name || !name[0] || !itemid || !itemid[0] || count <= 0 || !counted || maxcounted <= 0) return 0;
        int nq = questdefcount();
        loopi(nq)
        {
            const questdef *qd = questdefbyindex(i);
            const queststage *qs = queststageof(qd, queststate(name, qd->qid));
            const questobjective *gob = qs ? stageobj(qs, QOBJ_GATHER) : NULL;
            if(!gob) continue;
            if(strcmp(gob->objarg, itemid)) continue;
            questaddprogress(name, qd->qid, count);
            if(n < maxcounted) counted[n] = qd->qid;
            n++;
        }
        return n;
    }

    // --- gathering skills (Dec 29): rpg_skills(name, skill, xp), direct
    // SQL like recipes. Level is always derived from XP (gathering.h).
    int skillxp(const char *name, int skill)
    {
        if(!db || !name || !name[0] || skill < 0 || skill >= SKILL_COUNT) return 0;
        sqlite3_stmt *st = NULL;
        int xp = 0;
        if(sqlite3_prepare_v2(db, "SELECT xp FROM rpg_skills WHERE name=?1 AND skill=?2", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(st, 2, skill);
            if(sqlite3_step(st) == SQLITE_ROW) xp = sqlite3_column_int(st, 0);
            sqlite3_finalize(st);
        }
        return xp < 0 ? 0 : xp;
    }

    int addskillxp(const char *name, int skill, int amount, bool *leveledup)
    {
        if(leveledup) *leveledup = false;
        if(!db || !name || !name[0] || skill < 0 || skill >= SKILL_COUNT || amount <= 0) return -1;
        int before = skillxp(name, skill);
        sqlite3_stmt *st = NULL;
        bool ok = false;
        if(sqlite3_prepare_v2(db,
            "INSERT INTO rpg_skills(name, skill, xp) VALUES(?1, ?2, ?3) "
            "ON CONFLICT(name, skill) DO UPDATE SET xp = xp + ?3", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(st, 2, skill);
            sqlite3_bind_int(st, 3, amount);
            ok = stepdone(db, st, "addskillxp");
            sqlite3_finalize(st);
        }
        if(!ok)
        {
            conoutf(CON_ERROR, "rpg: gathering: skill XP write failed for '%s' skill %d (+%d)", name, skill, amount);
            return -1;
        }
        int after = skillxp(name, skill);
        if(leveledup) *leveledup = skilllevelforxp(after) > skilllevelforxp(before);
        return after;
    }

    // --- party + safety v1: mute/block lists (server-side) ---
    static bool hasrow(const char *table, const char *owner, const char *target)
    {
        if(!db || !owner || !owner[0] || !target || !target[0]) return false;
        sqlite3_stmt *st = NULL;
        defformatstring(sql)("SELECT 1 FROM %s WHERE owner=? AND target=?", table);
        if(sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_text(st, 1, owner, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, target, -1, SQLITE_STATIC);
        bool found = sqlite3_step(st) == SQLITE_ROW;
        sqlite3_finalize(st);
        return found;
    }
    static bool togglerow(const char *table, const char *owner, const char *target)
    {
        if(!db || !owner || !owner[0] || !target || !target[0]) return false;
        if(hasrow(table, owner, target))
        {
            defformatstring(sql)("DELETE FROM %s WHERE owner=? AND target=?", table);
            sqlite3_stmt *st = NULL;
            if(sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK)
            {
                sqlite3_bind_text(st, 1, owner, -1, SQLITE_STATIC);
                sqlite3_bind_text(st, 2, target, -1, SQLITE_STATIC);
                stepdone(db, st, "togglerow");
                sqlite3_finalize(st);
            }
            return false; // now unmuted/unblocked
        }
        defformatstring(sql)("INSERT INTO %s(owner, target) VALUES(?, ?)", table);
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, owner, -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 2, target, -1, SQLITE_STATIC);
            stepdone(db, st, "togglerow");
            sqlite3_finalize(st);
        }
        return true; // now muted/blocked
    }
    bool ismuted(const char *owner, const char *target) { return hasrow("rpg_mutes", owner, target); }
    bool togglemute(const char *owner, const char *target) { return togglerow("rpg_mutes", owner, target); }
    bool isblocked(const char *owner, const char *target) { return hasrow("rpg_blocks", owner, target); }
    bool toggleblock(const char *owner, const char *target) { return togglerow("rpg_blocks", owner, target); }

    // --- clan system v1: persisted membership ---
    int clan_create(const char *name, const char *tag, const char *leader)
    {
        if(!db || !name || !name[0] || !tag || !tag[0] || !leader || !leader[0]) return -1;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "INSERT INTO rpg_clans(name, tag, leader, created) VALUES(?,?,?,?)", -1, &st, NULL) != SQLITE_OK) return -1;
        sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, tag, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 3, leader, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)time(NULL));
        int rc = sqlite3_step(st);
        sqlite3_finalize(st);
        if(rc != SQLITE_DONE) return -1; // name taken (UNIQUE) or other error
        int id = (int)sqlite3_last_insert_rowid(db);
        clan_addmember(id, leader, CLAN_RANK_LEADER);
        clan_ranks_ensure(id); // .148: seed the 3 default ranks + privileges
        return id;
    }
    int clan_of(const char *name)
    {
        if(!db || !name || !name[0]) return 0;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "SELECT clan_id FROM rpg_clan_members WHERE name=?", -1, &st, NULL) != SQLITE_OK) return 0;
        sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
        int id = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int(st, 0) : 0;
        sqlite3_finalize(st);
        return id;
    }
    int clan_rank(const char *name)
    {
        if(!db || !name || !name[0]) return -1;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "SELECT rank FROM rpg_clan_members WHERE name=?", -1, &st, NULL) != SQLITE_OK) return -1;
        sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
        int r = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int(st, 0) : -1;
        sqlite3_finalize(st);
        return r;
    }
    bool clan_info(int id, char *name, char *tag, char *leader)
    {
        if(!db || id <= 0) return false;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "SELECT name, tag, leader FROM rpg_clans WHERE id=?", -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_int(st, 1, id);
        bool ok = sqlite3_step(st) == SQLITE_ROW;
        if(ok)
        {
            if(name) copystring(name, (const char *)sqlite3_column_text(st, 0));
            if(tag) copystring(tag, (const char *)sqlite3_column_text(st, 1));
            if(leader) copystring(leader, (const char *)sqlite3_column_text(st, 2));
        }
        sqlite3_finalize(st);
        return ok;
    }
    bool clan_addmember(int id, const char *name, int rank)
    {
        if(!db || id <= 0 || !name || !name[0]) return false;
        if(clan_of(name) != 0) return false; // one clan per character
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO rpg_clan_members(clan_id, name, rank) VALUES(?,?,?)", -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_int(st, 1, id);
        sqlite3_bind_text(st, 2, name, -1, SQLITE_STATIC);
        sqlite3_bind_int(st, 3, rank);
        int rc = sqlite3_step(st);
        sqlite3_finalize(st);
        return rc == SQLITE_DONE;
    }
    void clan_removemember(const char *name)
    {
        if(!db || !name || !name[0]) return;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "DELETE FROM rpg_clan_members WHERE name=?", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
            stepdone(db, st, "clan_removemember");
            sqlite3_finalize(st);
        }
    }
    bool clan_setrank(const char *name, int rank)
    {
        if(!db || !name || !name[0] || rank < 0) return false;
        // .148: ranks are stored per clan now, so the bound is the clan's
        // rank count, not the old fixed 0..2.
        int id = clan_of(name);
        if(id <= 0 || rank >= clan_rankcount(id)) return false;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "UPDATE rpg_clan_members SET rank=? WHERE name=?", -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_int(st, 1, rank);
        sqlite3_bind_text(st, 2, name, -1, SQLITE_STATIC);
        stepdone(db, st, "clan_setrank");
        sqlite3_finalize(st);
        return sqlite3_changes(db) > 0;
    }
    void clan_disband(int id)
    {
        if(!db || id <= 0) return;
        defformatstring(s1)("DELETE FROM rpg_clan_members WHERE clan_id=%d", id);
        defformatstring(s2)("DELETE FROM rpg_clans WHERE id=%d", id);
        defformatstring(s3)("DELETE FROM rpg_clan_ranks WHERE clan_id=%d", id); // .148
        defformatstring(s4)("DELETE FROM rpg_clan_log WHERE clan_id=%d", id); // .148
        execsql(s1); execsql(s2); execsql(s3); execsql(s4);
    }
    int clan_membercount(int id)
    {
        if(!db || id <= 0) return 0;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM rpg_clan_members WHERE clan_id=?", -1, &st, NULL) != SQLITE_OK) return 0;
        sqlite3_bind_int(st, 1, id);
        int n = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int(st, 0) : 0;
        sqlite3_finalize(st);
        return n;
    }
    void clan_tagof(const char *name, char *tag)
    {
        if(tag) tag[0] = '\0';
        if(!db || !name || !name[0] || !tag) return;
        int id = clan_of(name);
        if(id <= 0) return;
        clan_info(id, NULL, tag, NULL);
    }
    int clan_memberlist(int id, char names[][64], int *ranks, int max)
    {
        if(!db || id <= 0 || !names || max <= 0) return 0;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "SELECT name, rank FROM rpg_clan_members WHERE clan_id=? ORDER BY rank, name", -1, &st, NULL) != SQLITE_OK) return 0;
        sqlite3_bind_int(st, 1, id);
        int n = 0;
        while(n < max && sqlite3_step(st) == SQLITE_ROW)
        {
            copystring(names[n], (const char *)sqlite3_column_text(st, 0), 64);
            if(ranks) ranks[n] = sqlite3_column_int(st, 1);
            n++;
        }
        sqlite3_finalize(st);
        return n;
    }

    // --- social window v1 (.148, Nov 25) ---
    // Payload-safe copy: notes/MOTD/rank names travel inside \x1f-field
    // lines, so newlines and \x1f must never survive into a stored value.
    static void soc_clean(char *dst, const char *src, int maxlen)
    {
        if(!dst || maxlen <= 0) return;
        dst[0] = '\0';
        if(!src) return;
        int n = 0;
        for(int i = 0; src[i] && n < maxlen - 1; i++)
        {
            char c = src[i];
            if(c == '\n' || c == '\r' || c == '\x1f') c = ' ';
            dst[n++] = c;
        }
        dst[n] = '\0';
    }
    int clan_priv_default(int rank)
    {
        if(rank <= 0) return CLAN_PRIV_ALL; // Leader
        if(rank == 1) return CLAN_PRIV_INVITE|CLAN_PRIV_KICK|CLAN_PRIV_PROMOTE|CLAN_PRIV_MOTD|CLAN_PRIV_NOTE|CLAN_PRIV_ONOTE|CLAN_PRIV_CHAT; // Officer
        return CLAN_PRIV_CHAT; // Member and any custom rank
    }
    // Raw rank-row count, no seeding (clan_ranks_ensure uses it to decide).
    static int clan_rankcount_raw(int id)
    {
        if(!db || id <= 0) return 0;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM rpg_clan_ranks WHERE clan_id=?", -1, &st, NULL) != SQLITE_OK) return 0;
        sqlite3_bind_int(st, 1, id);
        int n = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int(st, 0) : 0;
        sqlite3_finalize(st);
        return n;
    }
    void clan_ranks_ensure(int id)
    {
        if(!db || id <= 0) return;
        if(clan_rankcount_raw(id) > 0) return;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO rpg_clan_ranks(clan_id, rank, name, privs) VALUES(?,?,?,?)", -1, &st, NULL) != SQLITE_OK) return;
        const char *names[] = { "Leader", "Officer", "Member" };
        loopi(3)
        {
            sqlite3_bind_int(st, 1, id);
            sqlite3_bind_int(st, 2, i);
            sqlite3_bind_text(st, 3, names[i], -1, SQLITE_STATIC);
            sqlite3_bind_int(st, 4, clan_priv_default(i));
            stepdone(db, st, "clan_ranks_ensure");
            sqlite3_reset(st);
            sqlite3_clear_bindings(st);
        }
        sqlite3_finalize(st);
    }
    int clan_rankcount(int id)
    {
        if(!db || id <= 0) return 0;
        // Ensure first: pre-.148 clans have no rank rows yet, and the count
        // is the gate for setrank, so it must see the seeded defaults.
        if(clan_rankcount_raw(id) == 0) clan_ranks_ensure(id);
        return clan_rankcount_raw(id);
    }
    bool clan_rankname(int id, int rank, char *buf, int buflen)
    {
        if(!buf || buflen <= 0) return false;
        buf[0] = '\0';
        if(!db || id <= 0 || rank < 0) return false;
        clan_ranks_ensure(id);
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "SELECT name FROM rpg_clan_ranks WHERE clan_id=? AND rank=?", -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_int(st, 1, id);
        sqlite3_bind_int(st, 2, rank);
        bool ok = sqlite3_step(st) == SQLITE_ROW;
        if(ok) copystring(buf, (const char *)sqlite3_column_text(st, 0), buflen);
        sqlite3_finalize(st);
        return ok;
    }
    int clan_rankprivs(int id, int rank)
    {
        if(!db || id <= 0 || rank < 0) return 0;
        if(rank == 0) return CLAN_PRIV_ALL; // Leader: always everything
        clan_ranks_ensure(id);
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "SELECT privs FROM rpg_clan_ranks WHERE clan_id=? AND rank=?", -1, &st, NULL) != SQLITE_OK) return clan_priv_default(rank);
        sqlite3_bind_int(st, 1, id);
        sqlite3_bind_int(st, 2, rank);
        int p = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int(st, 0) : clan_priv_default(rank);
        sqlite3_finalize(st);
        return p;
    }
    bool clan_haspriv(const char *name, int priv)
    {
        if(!name || !name[0]) return false;
        int id = clan_of(name);
        if(id <= 0) return false;
        int rank = clan_rank(name);
        if(rank < 0) return false;
        if(rank == 0) return true; // Leader always
        return (clan_rankprivs(id, rank) & priv) != 0;
    }
    bool clan_setrankname(int id, int rank, const char *name)
    {
        if(!db || id <= 0 || rank < 0 || !name || !name[0]) return false;
        char clean[32]; soc_clean(clean, name, sizeof(clean));
        if(strlen(clean) < 2 || strlen(clean) > 16) return false;
        clan_ranks_ensure(id);
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "UPDATE rpg_clan_ranks SET name=? WHERE clan_id=? AND rank=?", -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_text(st, 1, clean, -1, SQLITE_STATIC);
        sqlite3_bind_int(st, 2, id);
        sqlite3_bind_int(st, 3, rank);
        stepdone(db, st, "clan_setrankname");
        sqlite3_finalize(st);
        return sqlite3_changes(db) > 0;
    }
    bool clan_setrankpriv(int id, int rank, int priv, bool on)
    {
        if(!db || id <= 0 || rank <= 0 || priv <= 0) return false; // rank 0 (Leader) is always ALL; never stored
        clan_ranks_ensure(id);
        int cur = clan_rankprivs(id, rank);
        int next = on ? (cur | priv) : (cur & ~priv);
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "UPDATE rpg_clan_ranks SET privs=? WHERE clan_id=? AND rank=?", -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_int(st, 1, next);
        sqlite3_bind_int(st, 2, id);
        sqlite3_bind_int(st, 3, rank);
        stepdone(db, st, "clan_setrankpriv");
        sqlite3_finalize(st);
        return sqlite3_changes(db) > 0;
    }
    bool clan_rankadd(int id, const char *name)
    {
        if(!db || id <= 0) return false;
        clan_ranks_ensure(id);
        int n = clan_rankcount(id);
        if(n < 2 || n >= 8) return false;
        char clean[32];
        if(name && name[0]) soc_clean(clean, name, sizeof(clean));
        else formatstring(clean)("Rank %d", n + 1);
        if(strlen(clean) < 2 || strlen(clean) > 16) return false;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "INSERT INTO rpg_clan_ranks(clan_id, rank, name, privs) VALUES(?,?,?,?)", -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_int(st, 1, id);
        sqlite3_bind_int(st, 2, n);
        sqlite3_bind_text(st, 3, clean, -1, SQLITE_STATIC);
        sqlite3_bind_int(st, 4, clan_priv_default(n));
        int rc = sqlite3_step(st);
        sqlite3_finalize(st);
        return rc == SQLITE_DONE;
    }
    bool clan_rankdel(int id)
    {
        if(!db || id <= 0) return false;
        clan_ranks_ensure(id);
        int n = clan_rankcount(id);
        if(n <= 2) return false; // always keep Leader + at least one more rank
        // Only the lowest rank may go, and only when no member holds it.
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM rpg_clan_members WHERE clan_id=? AND rank=?", -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_int(st, 1, id);
        sqlite3_bind_int(st, 2, n - 1);
        int held = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int(st, 0) : 0;
        sqlite3_finalize(st);
        if(held > 0) return false;
        if(sqlite3_prepare_v2(db, "DELETE FROM rpg_clan_ranks WHERE clan_id=? AND rank=?", -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_int(st, 1, id);
        sqlite3_bind_int(st, 2, n - 1);
        stepdone(db, st, "clan_rankdel");
        sqlite3_finalize(st);
        return sqlite3_changes(db) > 0;
    }
    bool clan_setnote(const char *name, const char *note, bool officer)
    {
        if(!db || !name || !name[0] || !note) return false;
        char clean[32]; soc_clean(clean, note, sizeof(clean));
        if(strlen(clean) > 31) clean[31] = '\0';
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, officer ? "UPDATE rpg_clan_members SET onote=? WHERE name=?" : "UPDATE rpg_clan_members SET note=? WHERE name=?", -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_text(st, 1, clean, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, name, -1, SQLITE_STATIC);
        stepdone(db, st, "clan_setnote");
        sqlite3_finalize(st);
        return sqlite3_changes(db) > 0;
    }
    bool clan_getnotes(const char *name, char *note, int notelen, char *onote, int onotelen)
    {
        if(note && notelen > 0) note[0] = '\0';
        if(onote && onotelen > 0) onote[0] = '\0';
        if(!db || !name || !name[0]) return false;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "SELECT note, onote FROM rpg_clan_members WHERE name=?", -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
        bool ok = sqlite3_step(st) == SQLITE_ROW;
        if(ok)
        {
            if(note) copystring(note, (const char *)sqlite3_column_text(st, 0), notelen);
            if(onote) copystring(onote, (const char *)sqlite3_column_text(st, 1), onotelen);
        }
        sqlite3_finalize(st);
        return ok;
    }
    bool clan_setmotd(int id, const char *motd)
    {
        if(!db || id <= 0 || !motd) return false;
        char clean[129]; soc_clean(clean, motd, sizeof(clean));
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "UPDATE rpg_clans SET motd=? WHERE id=?", -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_text(st, 1, clean, -1, SQLITE_STATIC);
        sqlite3_bind_int(st, 2, id);
        stepdone(db, st, "clan_setmotd");
        sqlite3_finalize(st);
        return sqlite3_changes(db) > 0;
    }
    bool clan_getmotd(int id, char *buf, int buflen)
    {
        if(!buf || buflen <= 0) return false;
        buf[0] = '\0';
        if(!db || id <= 0) return false;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "SELECT motd FROM rpg_clans WHERE id=?", -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_int(st, 1, id);
        bool ok = sqlite3_step(st) == SQLITE_ROW;
        if(ok) copystring(buf, (const char *)sqlite3_column_text(st, 0), buflen);
        sqlite3_finalize(st);
        return ok;
    }
    bool clan_setinfo(int id, const char *info)
    {
        if(!db || id <= 0 || !info) return false;
        // 120 chars: the INFO line rides the roster payload in <200-char
        // chunks, so the stored text must leave room for its prefix.
        char clean[121]; soc_clean(clean, info, sizeof(clean));
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "UPDATE rpg_clans SET info=? WHERE id=?", -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_text(st, 1, clean, -1, SQLITE_STATIC);
        sqlite3_bind_int(st, 2, id);
        stepdone(db, st, "clan_setinfo");
        sqlite3_finalize(st);
        return sqlite3_changes(db) > 0;
    }
    bool clan_getinfo(int id, char *buf, int buflen)
    {
        if(!buf || buflen <= 0) return false;
        buf[0] = '\0';
        if(!db || id <= 0) return false;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "SELECT info FROM rpg_clans WHERE id=?", -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_int(st, 1, id);
        bool ok = sqlite3_step(st) == SQLITE_ROW;
        if(ok) copystring(buf, (const char *)sqlite3_column_text(st, 0), buflen);
        sqlite3_finalize(st);
        return ok;
    }
    void clan_log(int id, const char *actor, const char *action, const char *target)
    {
        if(!db || id <= 0 || !actor || !action) return;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "INSERT INTO rpg_clan_log(clan_id, ts, actor, action, target) VALUES(?,?,?,?,?)", -1, &st, NULL) != SQLITE_OK) return;
        sqlite3_bind_int(st, 1, id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)time(NULL));
        sqlite3_bind_text(st, 3, actor, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 4, action, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 5, target ? target : "", -1, SQLITE_STATIC);
        stepdone(db, st, "clan_log");
        sqlite3_finalize(st);
    }
    int clan_loglist(int id, char lines[][256], int max)
    {
        if(!db || id <= 0 || !lines || max <= 0) return 0;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "SELECT ts, actor, action, target FROM rpg_clan_log WHERE clan_id=? ORDER BY ts DESC, rowid DESC LIMIT ?", -1, &st, NULL) != SQLITE_OK) return 0;
        sqlite3_bind_int(st, 1, id);
        sqlite3_bind_int(st, 2, max);
        int n = 0;
        while(n < max && sqlite3_step(st) == SQLITE_ROW)
        {
            int ts = sqlite3_column_int(st, 0);
            const char *actor = (const char *)sqlite3_column_text(st, 1);
            const char *action = (const char *)sqlite3_column_text(st, 2);
            const char *target = (const char *)sqlite3_column_text(st, 3);
            formatstring(lines[n])("%d\x1f%s\x1f%s\x1f%s", ts, actor ? actor : "", action ? action : "", target ? target : "");
            n++;
        }
        sqlite3_finalize(st);
        return n;
    }
    bool resolvecharname(const char *name, char *out, int outlen)
    {
        if(out && outlen > 0) out[0] = '\0';
        if(!db || !name || !name[0] || !out || outlen <= 0) return false;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "SELECT name FROM characters WHERE name=? COLLATE NOCASE", -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
        bool ok = sqlite3_step(st) == SQLITE_ROW;
        if(ok) copystring(out, (const char *)sqlite3_column_text(st, 0), outlen);
        sqlite3_finalize(st);
        return ok && out[0];
    }
    bool friend_add(const char *owner, const char *target)
    {
        if(!db || !owner || !owner[0] || !target || !target[0] || !strcmp(owner, target)) return false;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO rpg_friends(owner, friend, added) VALUES(?,?,?)", -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_text(st, 1, owner, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, target, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)time(NULL));
        int rc = sqlite3_step(st);
        sqlite3_finalize(st);
        return rc == SQLITE_DONE && sqlite3_changes(db) > 0;
    }
    bool friend_remove(const char *owner, const char *target)
    {
        if(!db || !owner || !owner[0] || !target || !target[0]) return false;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "DELETE FROM rpg_friends WHERE owner=? AND friend=?", -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_text(st, 1, owner, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, target, -1, SQLITE_STATIC);
        stepdone(db, st, "friend_remove");
        sqlite3_finalize(st);
        return sqlite3_changes(db) > 0;
    }
    bool friend_is(const char *owner, const char *target)
    {
        if(!db || !owner || !owner[0] || !target || !target[0]) return false;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "SELECT 1 FROM rpg_friends WHERE owner=? AND friend=?", -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_text(st, 1, owner, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, target, -1, SQLITE_STATIC);
        bool ok = sqlite3_step(st) == SQLITE_ROW;
        sqlite3_finalize(st);
        return ok;
    }
    int friend_list(const char *owner, char names[][64], int max)
    {
        if(!db || !owner || !owner[0] || !names || max <= 0) return 0;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "SELECT friend FROM rpg_friends WHERE owner=? ORDER BY friend", -1, &st, NULL) != SQLITE_OK) return 0;
        sqlite3_bind_text(st, 1, owner, -1, SQLITE_STATIC);
        int n = 0;
        while(n < max && sqlite3_step(st) == SQLITE_ROW)
        {
            copystring(names[n], (const char *)sqlite3_column_text(st, 0), 64);
            n++;
        }
        sqlite3_finalize(st);
        return n;
    }
    bool charinfo(const char *name, int *level, char *archetype, int alen, char *map, int mlen, int *lastseen)
    {
        if(level) *level = 1;
        if(archetype && alen > 0) archetype[0] = '\0';
        if(map && mlen > 0) map[0] = '\0';
        if(lastseen) *lastseen = 0;
        if(!db || !name || !name[0]) return false;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "SELECT level, archetype, map, last_seen FROM characters WHERE name=?", -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
        bool ok = sqlite3_step(st) == SQLITE_ROW;
        if(ok)
        {
            if(level) *level = sqlite3_column_int(st, 0);
            if(archetype) copystring(archetype, (const char *)sqlite3_column_text(st, 1), alen);
            if(map) copystring(map, (const char *)sqlite3_column_text(st, 2), mlen);
            if(lastseen) *lastseen = sqlite3_column_int(st, 3);
        }
        sqlite3_finalize(st);
        return ok;
    }
    bool charisbot(const char *name)
    {
        if(!db || !name || !name[0]) return false;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "SELECT bot FROM characters WHERE name=?", -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
        bool b = sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) != 0;
        sqlite3_finalize(st);
        return b;
    }
    int mutelist(const char *owner, char names[][64], int max)
    {
        if(!db || !owner || !owner[0] || !names || max <= 0) return 0;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "SELECT target FROM rpg_mutes WHERE owner=? ORDER BY target", -1, &st, NULL) != SQLITE_OK) return 0;
        sqlite3_bind_text(st, 1, owner, -1, SQLITE_STATIC);
        int n = 0;
        while(n < max && sqlite3_step(st) == SQLITE_ROW)
        {
            copystring(names[n], (const char *)sqlite3_column_text(st, 0), 64);
            n++;
        }
        sqlite3_finalize(st);
        return n;
    }
    int blocklist(const char *owner, char names[][64], int max)
    {
        if(!db || !owner || !owner[0] || !names || max <= 0) return 0;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(db, "SELECT target FROM rpg_blocks WHERE owner=? ORDER BY target", -1, &st, NULL) != SQLITE_OK) return 0;
        sqlite3_bind_text(st, 1, owner, -1, SQLITE_STATIC);
        int n = 0;
        while(n < max && sqlite3_step(st) == SQLITE_ROW)
        {
            copystring(names[n], (const char *)sqlite3_column_text(st, 0), 64);
            n++;
        }
        sqlite3_finalize(st);
        return n;
    }
    void fmt_timeago(int ts, char *buf, int buflen)
    {
        if(!buf || buflen <= 0) return;
        if(ts <= 0) { copystring(buf, "never", buflen); return; }
        int diff = (int)time(NULL) - ts;
        if(diff < 0) diff = 0;
        if(diff < 60) copystring(buf, "just now", buflen);
        else if(diff < 3600) formatstring(buf)("%dm ago", diff / 60);
        else if(diff < 86400) formatstring(buf)("%dh ago", diff / 3600);
        else if(diff < 86400 * 30) formatstring(buf)("%dd ago", diff / 86400);
        else formatstring(buf)("%dmo ago", diff / (86400 * 30));
    }

    // --- clan system v1: client presentation cache ---
    static int clclan_id = 0, clclan_rank = -1;
    static string clclan_name, clclan_tag;
    void setclientclan(int id, int rank, const char *name, const char *tag)
    {
        clclan_id = id; clclan_rank = rank;
        copystring(clclan_name, name ? name : "");
        copystring(clclan_tag, tag ? tag : "");
    }
    bool getclientclan(int &id, int &rank, char *name, char *tag)
    {
        id = clclan_id; rank = clclan_rank;
        if(name) copystring(name, clclan_name);
        if(tag) copystring(tag, clclan_tag);
        return clclan_id > 0;
    }
    // --- character select (ITEM 5): client-side direct rpg.db access ---
    static sqlite3 *chardb_open()
    {
        const char *p = findfile("rpg.db", "w");
        if(!p) p = "rpg.db";
        // also try the home dir explicitly
        {
            const char *h = getenv("HOME");
            if(h)
            {
                defformatstring(hp)("%s/.shattered-shield/rpg.db", h);
                FILE *f = fopen(hp, "r");
                if(f) { fclose(f); p = hp; }
            }
        }
        sqlite3 *cdb = NULL;
        if(sqlite3_open(p, &cdb) != SQLITE_OK) { if(cdb) sqlite3_close(cdb); return NULL; }
        // MMO hardening (Nov 27): wait out a tick write instead of
        // failing a create on SQLITE_BUSY. WAL mode itself is a property
        // of the file, set once by the main handle in init().
        sqlite3_busy_timeout(cdb, 5000);
        return cdb;
    }
    // --- character-delete tombstones (Dec 23 2026) ---
    // chardelete_owner (server-side delete) records the name here;
    // charimport_owner and claimchar_owner refuse tombstoned names,
    // so a stale local DB row offered on the next charlist refresh
    // (the delete reply had not removed it yet, a second install,
    // a disconnect before the reply) cannot re-register a deleted
    // character and re-take its slot. The local import is a
    // one-time migration for characters that were never on the
    // server; a name that WAS on the server and was deleted must
    // only come back through an explicit manual create, and
    // charcreate_owner clears the tombstone on success so the
    // name is reusable. Name match is case-insensitive (the
    // delete-confirm UI already treats names that way), so a
    // case-variant stale row cannot slip past either.
    static void tombstone_ensure(sqlite3 *cdb)
    {
        char *err = NULL;
        sqlite3_exec(cdb, "CREATE TABLE IF NOT EXISTS rpg_char_tombstones("
                          "name TEXT PRIMARY KEY COLLATE NOCASE,"
                          "owner TEXT NOT NULL DEFAULT '',"
                          "deleted_at INTEGER NOT NULL DEFAULT 0)", NULL, NULL, &err);
        sqlite3_free(err);
    }
    static bool char_tombstoned(sqlite3 *cdb, const char *name)
    {
        if(!cdb || !name || !name[0]) return false;
        tombstone_ensure(cdb);
        bool found = false;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(cdb, "SELECT 1 FROM rpg_char_tombstones WHERE name=?1", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
            found = sqlite3_step(st) == SQLITE_ROW;
            sqlite3_finalize(st);
        }
        return found;
    }
    static void tombstone_add(sqlite3 *cdb, const char *name, const char *owner)
    {
        if(!cdb || !name || !name[0]) return;
        tombstone_ensure(cdb);
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(cdb, "INSERT OR REPLACE INTO rpg_char_tombstones(name, owner, deleted_at) VALUES(?1, ?2, ?3)", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 2, owner ? owner : "", -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 3, (sqlite3_int64)time(NULL));
            stepdone(cdb, st, "char tombstone");
            sqlite3_finalize(st);
        }
        else conoutf(CON_ERROR, "rpg: could not record delete tombstone for '%s': %s", name, sqlite3_errmsg(cdb));
    }
    static void tombstone_clear(sqlite3 *cdb, const char *name)
    {
        if(!cdb || !name || !name[0]) return;
        tombstone_ensure(cdb);
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(cdb, "DELETE FROM rpg_char_tombstones WHERE name=?1", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
            stepdone(cdb, st, "char tombstone clear");
            sqlite3_finalize(st);
        }
    }
    // --- no-login ownership (v0.1.162, Dec 3) ---
    // The server's characters.owner column holds the persistent
    // per-install client id ("" = unclaimed: created before the login
    // removal, or by the legacy/bot path). The NAME is the unique key
    // (characters.name PRIMARY KEY): a server-side create enforces
    // name uniqueness, and a delete frees the name.
    bool charowner(const char *name, char *owner, int max)
    {
        if(owner && max > 0) owner[0] = '\0';
        if(!name || !name[0]) return false;
        sqlite3 *cdb = chardb_open();
        if(!cdb) return false;
        bool found = false;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(cdb, "SELECT owner FROM characters WHERE name=?1", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
            if(sqlite3_step(st) == SQLITE_ROW)
            {
                found = true;
                const char *o = (const char *)sqlite3_column_text(st, 0);
                if(owner && max > 0) copystring(owner, o ? o : "", max);
            }
            sqlite3_finalize(st);
        }
        else
        {
            // Pre-migration DB (no owner column yet): fall back to a
            // bare existence check so the row still reports (unclaimed).
            // The server's init() runs the migration before any load,
            // so this only fires for a stale handle.
            sqlite3_stmt *ex = NULL;
            if(sqlite3_prepare_v2(cdb, "SELECT 1 FROM characters WHERE name=?1", -1, &ex, NULL) == SQLITE_OK)
            {
                sqlite3_bind_text(ex, 1, name, -1, SQLITE_TRANSIENT);
                if(sqlite3_step(ex) == SQLITE_ROW) found = true;
                sqlite3_finalize(ex);
            }
        }
        sqlite3_close(cdb);
        return found;
    }
    int charcount_owner(const char *clientid)
    {
        if(!clientid || !clientid[0]) return 0;
        sqlite3 *cdb = chardb_open();
        if(!cdb) return 0;
        int count = 0;
        sqlite3_stmt *st = NULL;
        // Pre-migration DB (no owner column): the prepare fails and the
        // count stays 0 — no character can be owned yet.
        if(sqlite3_prepare_v2(cdb, "SELECT COUNT(*) FROM characters WHERE owner=?1 AND bot=0", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, clientid, -1, SQLITE_TRANSIENT);
            if(sqlite3_step(st) == SQLITE_ROW) count = sqlite3_column_int(st, 0);
            sqlite3_finalize(st);
        }
        sqlite3_close(cdb);
        return count;
    }
    bool char_canenter(const char *clientid, const char *name)
    {
        if(!name || !name[0]) return false;
        if(!clientid || !clientid[0]) return true; // legacy/bot path: no ownership to enforce
        char owner[64]; owner[0] = '\0';
        if(!charowner(name, owner, sizeof(owner))) return true; // no row yet: created under this client
        if(!owner[0]) return true; // unclaimed: claimable (cap checked at claim time)
        return !strcmp(owner, clientid);
    }
    bool claimchar_owner(const char *clientid, const char *name)
    {
        if(!clientid || !clientid[0] || !name || !name[0]) return false;
        if(charcount_owner(clientid) >= 3) return false;
        sqlite3 *cdb = chardb_open();
        if(!cdb) return false;
        // Delete tombstone (Dec 23 2026): never auto-claim a name
        // that was deleted server-side, even if an unclaimed row
        // somehow exists again. Manual create is the only way back.
        if(char_tombstoned(cdb, name))
        {
            conoutf("rpg: claim of deleted character '%s' refused (tombstone)", name);
            sqlite3_close(cdb);
            return false;
        }
        bool ok = false;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(cdb, "UPDATE characters SET owner=?1 WHERE name=?2 AND owner='' AND bot=0", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, clientid, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 2, name, -1, SQLITE_TRANSIENT);
            ok = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(cdb) > 0;
            sqlite3_finalize(st);
        }
        sqlite3_close(cdb);
        if(ok) conoutf("rpg: character '%s' claimed", name);
        return ok;
    }
    // Bot-name pool for the charlist filter (must match server.cpp bg_botnames).
    // The first 12 are the battleground pool; the last 3 are the bots-repo
    // world bots (Wren/Kestrel/Lark, wanderers on rpg_01). The rpg.db file
    // is shared between the bots-repo builds and the main game, so world-bot
    // rows created by the bots repo persist here — and the main game's
    // 12-name filter let them through (Nov 13, v0.1.99 playtest: WREN and
    // KESTREL on the select screen, hiding Ed's characters). This pool is
    // now only a fallback for legacy/shared rows that predate the bot
    // column; the primary filter is the bot flag (see charlist).
    static const char *charlist_botnames[] = { "Aldric", "Brenna", "Cedric", "Delia", "Edric", "Fenna", "Gareth", "Helene", "Ivo", "Janna", "Kellan", "Lira", "Wren", "Kestrel", "Lark" };
    static bool charlist_isbot(const char *name)
    {
        if(!name) return false;
        // Case-insensitive: the select screen renders names in caps, and
        // a bot row may be stored in any case (the bots-repo world-bot
        // pool spells them "Wren"/"Kestrel", but a row stored as "WREN"
        // must still be caught). strcasecmp, not strcmp.
        loopi(sizeof(charlist_botnames)/sizeof(charlist_botnames[0]))
            if(!strcasecmp(name, charlist_botnames[i])) return true;
        return false;
    }
    // Does a character row with this name exist? Used by bg_fillbots:
    // a bot must never share a name with an existing row, or it would
    // inherit that character (and re-archetype it to Magi), and the
    // queue-end cleanup below would then delete a real character.
    bool charexists(const char *name)
    {
        if(!name || !name[0]) return false;
        sqlite3 *cdb = chardb_open();
        if(!cdb) return false;
        sqlite3_stmt *st = NULL;
        bool found = false;
        if(sqlite3_prepare_v2(cdb, "SELECT 1 FROM characters WHERE name=?1 LIMIT 1", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
            if(sqlite3_step(st) == SQLITE_ROW) found = true;
            sqlite3_finalize(st);
        }
        sqlite3_close(cdb);
        return found;
    }
    int charlist(char names[][64], int *levels, char archetypes[][32], char models[][64], int max)
    {
        if(max <= 0) return 0;
        sqlite3 *cdb = chardb_open();
        if(!cdb) return 0;
        sqlite3_stmt *st = NULL;
        int n = 0;
        // v0.1.42-test-fixes (Nov 3, Ed: Aldric/Brenna bot rows reappeared
        // in character select): battleground bots get real character rows
        // via onconnect (server.cpp bg_fillbots) and bg_deletebots never
        // removes them, so they persist and select lists them. Filter the
        // bot name pool out here at the DB level, not the GUI: the old
        // LIMIT let bot rows displace real characters. Pool must match
        // server.cpp bg_botnames exactly. Edge: a real player character
        // sharing a pool name is hidden too (no bot flag in the schema);
        // that needs a bot column, not a wider filter.
        // Nov 13, v0.1.99 playtest (WREN/KESTREL on the select screen):
        // the bot column now exists, so the primary filter is the bot
        // flag (set by bg_fillbots via setbot): rows with bot=1 are never
        // listed, whatever their name. The name-pool filter stays as a
        // fallback for legacy/shared rows that predate the flag (the
        // bots-repo world bots Wren/Kestrel/Lark share this DB). The
        // bot-aware query falls back to the plain query when the DB
        // predates the bot-column migration, so a stale DB still lists
        // characters instead of showing an empty select screen.
        // No-login (v0.1.162, Dec 3): this is the LOCAL list (every
        // non-bot row in the local DB). The server-side list is
        // charlist_owner below, scoped to the requesting client id.
        bool hasbot = false;
        if(sqlite3_prepare_v2(cdb, "SELECT name, level, archetype, appearance, bot FROM characters ORDER BY last_seen DESC", -1, &st, NULL) == SQLITE_OK)
        {
            hasbot = true;
        }
        else if(sqlite3_prepare_v2(cdb, "SELECT name, level, archetype, appearance FROM characters ORDER BY last_seen DESC", -1, &st, NULL) != SQLITE_OK)
        {
            sqlite3_close(cdb);
            return 0;
        }
        while(n < max && sqlite3_step(st) == SQLITE_ROW)
        {
            const char *nm = (const char *)sqlite3_column_text(st, 0);
            if(hasbot && sqlite3_column_int(st, 4) != 0) continue;
            if(charlist_isbot(nm)) continue;
            copystring(names[n], nm, 64);
            if(levels) levels[n] = sqlite3_column_int(st, 1);
            if(archetypes) copystring(archetypes[n], (const char *)sqlite3_column_text(st, 2), 32);
            if(models) copystring(models[n], (const char *)sqlite3_column_text(st, 3), 64);
            n++;
        }
        sqlite3_finalize(st);
        sqlite3_close(cdb);
        return n;
    }
    int charlist_details(char names[][64], int *levels, int *xps, int *coppers, int *embers, char archetypes[][32], char models[][64], char hotbars[][128], int max)
    {
        if(max <= 0) return 0;
        sqlite3 *cdb = chardb_open();
        if(!cdb) return 0;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(cdb, "SELECT name, level, xp, copper, embers, archetype, appearance, hotbar, bot FROM characters ORDER BY last_seen DESC", -1, &st, NULL) != SQLITE_OK)
        {
            sqlite3_close(cdb);
            return charlist(names, levels, archetypes, models, max);
        }
        int n = 0;
        while(n < max && sqlite3_step(st) == SQLITE_ROW)
        {
            const char *nm = (const char *)sqlite3_column_text(st, 0);
            if(sqlite3_column_int(st, 8) != 0 || charlist_isbot(nm)) continue;
            copystring(names[n], nm, 64);
            if(levels) levels[n] = sqlite3_column_int(st, 1);
            if(xps) xps[n] = sqlite3_column_int(st, 2);
            if(coppers) coppers[n] = sqlite3_column_int(st, 3);
            if(embers) embers[n] = sqlite3_column_int(st, 4);
            if(archetypes) copystring(archetypes[n], (const char *)sqlite3_column_text(st, 5), 32);
            if(models) copystring(models[n], (const char *)sqlite3_column_text(st, 6), 64);
            if(hotbars) copystring(hotbars[n], (const char *)sqlite3_column_text(st, 7), 128);
            n++;
        }
        sqlite3_finalize(st);
        sqlite3_close(cdb);
        return n;
    }
    // Server-side character list (v0.1.162): this client's characters
    // only (owner = clientid, bot rows excluded). Before listing,
    // legacy rows named in localnames (the client's own local DB) are
    // claimed for this client, cap permitting — the one-time migration
    // for characters created before the login removal, whose server
    // rows have owner "" and would otherwise never list.
    int charlist_owner(const char *clientid, const char **localnames, int nlocal, char names[][64], int *levels, char archetypes[][32], char models[][64], int max)
    {
        if(max <= 0 || !clientid || !clientid[0]) return 0;
        for(int i = 0; i < nlocal; i++)
            if(localnames[i] && localnames[i][0]) claimchar_owner(clientid, localnames[i]);
        sqlite3 *cdb = chardb_open();
        if(!cdb) return 0;
        sqlite3_stmt *st = NULL;
        int n = 0;
        bool hasbot = false;
        if(sqlite3_prepare_v2(cdb, "SELECT name, level, archetype, appearance, bot FROM characters WHERE owner=?1 ORDER BY last_seen DESC", -1, &st, NULL) == SQLITE_OK)
        {
            hasbot = true;
            sqlite3_bind_text(st, 1, clientid, -1, SQLITE_TRANSIENT);
        }
        else
        {
            sqlite3_close(cdb);
            return 0;
        }
        while(n < max && sqlite3_step(st) == SQLITE_ROW)
        {
            const char *nm = (const char *)sqlite3_column_text(st, 0);
            if(hasbot && sqlite3_column_int(st, 4) != 0) continue;
            if(charlist_isbot(nm)) continue;
            copystring(names[n], nm, 64);
            if(levels) levels[n] = sqlite3_column_int(st, 1);
            if(archetypes) copystring(archetypes[n], (const char *)sqlite3_column_text(st, 2), 32);
            if(models) copystring(models[n], (const char *)sqlite3_column_text(st, 3), 64);
            n++;
        }
        sqlite3_finalize(st);
        sqlite3_close(cdb);
        return n;
    }
    // Archetype for one character (class gating). Direct DB read; casts are
    // infrequent so no session caching. Magi class (Ed, Oct 21): characters
    // created before the merge store "Wizard"/"Sorceress" - normalize to
    // "Magi" so their spells keep gating correctly.
    bool chararchetype(const char *name, char *out, int max)
    {
        if(out && max > 0) out[0] = '\0';
        if(!name || !name[0]) return false;
        sqlite3 *cdb = chardb_open();
        if(!cdb) return false;
        bool ok = false;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(cdb, "SELECT archetype FROM characters WHERE name=?1", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
            if(sqlite3_step(st) == SQLITE_ROW)
            {
                copystring(out, (const char *)sqlite3_column_text(st, 0), max);
                if(!strcmp(out, "Wizard") || !strcmp(out, "Sorceress")) copystring(out, "Magi", max);
                ok = true;
            }
            sqlite3_finalize(st);
        }
        sqlite3_close(cdb);
        return ok;
    }
    bool setarchetype(const char *name, const char *arch)
    {
        if(!name || !name[0] || !arch) return false;
        sqlite3 *cdb = chardb_open();
        if(!cdb) return false;
        bool ok = false;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(cdb, "UPDATE characters SET archetype=?1 WHERE name=?2", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, arch, -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 2, name, -1, SQLITE_STATIC);
            ok = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(cdb) > 0;
            sqlite3_finalize(st);
        }
        sqlite3_close(cdb);
        return ok;
    }
    // Set a character's model (appearance) row. Mirror of setarchetype
    // (bot weapon fix, Nov 10): onconnect creates bot rows with an empty
    // appearance, so the model never matches the archetype and the bot
    // renders (and, via classfor, equips) as the wrong class.
    bool setmodel(const char *name, const char *model)
    {
        if(!name || !name[0] || !model) return false;
        sqlite3 *cdb = chardb_open();
        if(!cdb) return false;
        bool ok = false;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(cdb, "UPDATE characters SET appearance=?1 WHERE name=?2", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, model, -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 2, name, -1, SQLITE_STATIC);
            ok = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(cdb) > 0;
            sqlite3_finalize(st);
        }
        sqlite3_close(cdb);
        return ok;
    }
    // Set/clear a character's bot flag. Mirror of setarchetype/setmodel
    // (Nov 13, v0.1.99 playtest: bots on the select screen). bg_fillbots
    // calls setbot(name, true) right after onconnect creates the bot row,
    // so the row is durably marked as a bot and charlist can exclude it
    // by data instead of by name. No-op when the row is missing, and
    // harmless when the bot column does not exist yet (pre-migration DB):
    // the UPDATE then affects no rows and returns false.
    bool setbot(const char *name, bool bot)
    {
        if(!name || !name[0]) return false;
        sqlite3 *cdb = chardb_open();
        if(!cdb) return false;
        bool ok = false;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(cdb, "UPDATE characters SET bot=?1 WHERE name=?2", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_int(st, 1, bot ? 1 : 0);
            sqlite3_bind_text(st, 2, name, -1, SQLITE_STATIC);
            ok = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(cdb) > 0;
            sqlite3_finalize(st);
        }
        sqlite3_close(cdb);
        return ok;
    }
    // --- action-bar assignment (Nov 27) ---
    // Per-character hotbar layout in characters.hotbar (CSV of 10 ability
    // ids, slot 1..10, -1 = unassigned). The cache is name-keyed and
    // reloads from the DB when the character changes, so the per-frame
    // hotbar render never touches SQLite (chararchetype does a direct DB
    // read per call because casts are infrequent; the bar renders every
    // frame, so it needs the cache).
    static char hotbar_cache_name[64] = "";
    static int hotbar_cache_assign[HOTBAR_SLOTS];
    static bool hotbar_cache_valid = false;
    static void hotbar_cache_load(const char *name)
    {
        loopi(HOTBAR_SLOTS) hotbar_cache_assign[i] = -1;
        hotbar_cache_valid = false;
        if(!name || !name[0]) { hotbar_cache_name[0] = '\0'; return; }
        copystring(hotbar_cache_name, name, sizeof(hotbar_cache_name));
        int tmp[HOTBAR_SLOTS];
        if(gethotbar(name, tmp, HOTBAR_SLOTS))
        {
            loopi(HOTBAR_SLOTS) hotbar_cache_assign[i] = tmp[i];
            hotbar_cache_valid = true;
        }
    }
    static void hotbar_cache_ensure(const char *name)
    {
        if(!name || !name[0]) return;
        if(!hotbar_cache_valid || strcmp(hotbar_cache_name, name)) hotbar_cache_load(name);
    }
    bool gethotbar(const char *name, int *out, int max)
    {
        if(out && max > 0) loopi(max) out[i] = -1;
        if(!name || !name[0] || !out || max <= 0) return false;
        sqlite3 *cdb = chardb_open();
        if(!cdb) return false;
        bool ok = false;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(cdb, "SELECT hotbar FROM characters WHERE name=?1", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
            if(sqlite3_step(st) == SQLITE_ROW)
            {
                const char *csv = (const char *)sqlite3_column_text(st, 0);
                if(csv)
                {
                    // CSV of up to 10 ints; a short or malformed tail stays -1.
                    int n = 0;
                    const char *p = csv;
                    while(n < max && *p)
                    {
                        char *end = NULL;
                        long v = strtol(p, &end, 10);
                        if(end == p) break;
                        out[n++] = (int)v;
                        p = end;
                        if(*p == ',') p++;
                        else if(*p) break;
                    }
                }
                ok = true;
            }
            sqlite3_finalize(st);
        }
        sqlite3_close(cdb);
        return ok;
    }
    bool sethotbar(const char *name, const int *slots, int n)
    {
        if(!name || !name[0] || !slots || n <= 0) return false;
        string csv; csv[0] = '\0';
        loopi(HOTBAR_SLOTS)
        {
            int v = i < n ? slots[i] : -1;
            defformatstring(part)("%s%d", i ? "," : "", v);
            concatstring(csv, part);
        }
        sqlite3 *cdb = chardb_open();
        if(!cdb) return false;
        bool ok = false;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(cdb, "UPDATE characters SET hotbar=?1 WHERE name=?2", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, csv, -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 2, name, -1, SQLITE_STATIC);
            ok = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(cdb) > 0;
            sqlite3_finalize(st);
        }
        sqlite3_close(cdb);
        if(ok) hotbar_cache_load(name); // keep the session cache in step
        return ok;
    }
    int hotbarmap(const char *name, int *out, int max)
    {
        if(out && max > 0) loopi(max) out[i] = -1;
        if(!name || !name[0] || !out || max <= 0) return 0;
        hotbar_cache_ensure(name);
        char arch[32]; arch[0] = '\0';
        int ids[6]; int n = 0;
        if(classforname(name, arch, sizeof(arch))) n = classabilities(arch, ids, 6);
        int filled = 0;
        loopi(HOTBAR_SLOTS)
        {
            if(i >= max) break;
            int aid = hotbar_cache_assign[i];
            if(aid >= 0)
            {
                // Assigned slot: the stored ability must still be valid
                // and owned by this class, or the slot reads as empty
                // (stale rows from a re-rolled character fail closed).
                bool owned = validability(aid);
                if(owned)
                {
                    owned = false;
                    loopj(n) if(ids[j] == aid) owned = true;
                }
                if(!owned) aid = -1;
            }
            if(aid < 0)
            {
                // Auto-fill: the class list in order, unless this ability
                // is assigned to another slot (no ability appears twice).
                if(i < n)
                {
                    aid = ids[i];
                    loopj(HOTBAR_SLOTS) if(hotbar_cache_assign[j] == aid) { aid = -1; break; }
                }
                else aid = -1;
            }
            out[i] = aid;
            if(aid >= 0) filled++;
        }
        return filled;
    }
    int hotbarability(const char *name, int slot)
    {
        if(!name || !name[0] || slot < 1 || slot > HOTBAR_SLOTS) return -1;
        int map[HOTBAR_SLOTS];
        hotbarmap(name, map, HOTBAR_SLOTS);
        return map[slot-1];
    }
    bool hotbarassign(const char *name, int ability, int &slotout)
    {
        slotout = 0;
        if(!name || !name[0] || !validability(ability)) return false;
        char arch[32]; arch[0] = '\0';
        if(!classforname(name, arch, sizeof(arch))) return false;
        int ids[6]; int n = classabilities(arch, ids, 6);
        bool owned = false;
        loopi(n) if(ids[i] == ability) owned = true;
        if(!owned) return false;
        hotbar_cache_ensure(name);
        // Already assigned: no-op, report the existing slot.
        loopi(HOTBAR_SLOTS) if(hotbar_cache_assign[i] == ability) { slotout = i+1; return true; }
        // First free slot in the resolved map (auto-filled slots count as
        // taken; an empty auto slot counts as free once its ability moved).
        int map[HOTBAR_SLOTS];
        hotbarmap(name, map, HOTBAR_SLOTS);
        int free = -1;
        loopi(HOTBAR_SLOTS) if(map[i] < 0) { free = i; break; }
        if(free < 0) return false;
        int slots[HOTBAR_SLOTS];
        loopi(HOTBAR_SLOTS) slots[i] = hotbar_cache_assign[i];
        slots[free] = ability;
        if(!sethotbar(name, slots, HOTBAR_SLOTS)) return false;
        slotout = free+1;
        return true;
    }
    bool hotbarunassign(const char *name, int ability)
    {
        if(!name || !name[0] || !validability(ability)) return false;
        hotbar_cache_ensure(name);
        bool found = false;
        int slots[HOTBAR_SLOTS];
        loopi(HOTBAR_SLOTS)
        {
            slots[i] = hotbar_cache_assign[i];
            if(slots[i] == ability) { slots[i] = -1; found = true; }
        }
        if(!found) return false;
        return sethotbar(name, slots, HOTBAR_SLOTS);
    }
    int hotbarslot(const char *name, int ability)
    {
        if(!name || !name[0] || !validability(ability)) return 0;
        hotbar_cache_ensure(name);
        loopi(HOTBAR_SLOTS) if(hotbar_cache_assign[i] == ability) return i+1;
        return 0;
    }
    // Drag-and-drop step 1 (Dec 1): write one stored hotbar slot. Slot is
    // 1-based; ability -1 clears the slot. Any other ability must be valid
    // and owned by this character's class, the same checks hotbarassign
    // performs. A duplicate ability in two slots is refused by swapping:
    // the slot that already holds the ability takes this slot's old stored
    // value (or -1 when this slot was unassigned), so a drag onto an
    // occupied slot is a swap and a drag onto an auto-filled/empty slot
    // moves the ability there. Persists via sethotbar (cache reloads).
    bool hotbarset(const char *name, int slot, int ability)
    {
        if(!name || !name[0] || slot < 1 || slot > HOTBAR_SLOTS) return false;
        if(ability != -1)
        {
            if(!validability(ability)) return false;
            char arch[32]; arch[0] = '\0';
            if(!classforname(name, arch, sizeof(arch))) return false;
            int ids[6]; int n = classabilities(arch, ids, 6);
            bool owned = false;
            loopi(n) if(ids[i] == ability) owned = true;
            if(!owned) return false;
        }
        hotbar_cache_ensure(name);
        int slots[HOTBAR_SLOTS];
        loopi(HOTBAR_SLOTS) slots[i] = hotbar_cache_assign[i];
        int old = slots[slot-1];
        if(old == ability) return true; // no-op, already there
        if(ability >= 0)
            loopi(HOTBAR_SLOTS) if(slots[i] == ability) { slots[i] = old; break; }
        slots[slot-1] = ability;
        return sethotbar(name, slots, HOTBAR_SLOTS);
    }
    // Model dir for one character (used by rpg_enterworld to set the player
    // model). Direct DB read; infrequent so no session caching.
    bool charmodel(const char *name, char *out, int max)
    {
        if(out && max > 0) out[0] = '\0';
        if(!name || !name[0]) return false;
        sqlite3 *cdb = chardb_open();
        if(!cdb) return false;
        bool ok = false;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(cdb, "SELECT appearance FROM characters WHERE name=?1", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
            if(sqlite3_step(st) == SQLITE_ROW)
            {
                copystring(out, (const char *)sqlite3_column_text(st, 0), max);
                ok = true;
            }
            sqlite3_finalize(st);
        }
        sqlite3_close(cdb);
        return ok;
    }
    // Known outfit suffixes (must match ss_item_outfit values in items.cfg).
    static const char *outfitsuffixes[] = { "_ranger", "_peasant", NULL };
    bool applyoutfit(const char *name, const char *suffix, char *outmodel, int maxout)
    {
        if(outmodel && maxout > 0) outmodel[0] = '\0';
        if(!name || !name[0]) return false;
        char cur[64]; cur[0] = '\0';
        if(!charmodel(name, cur, sizeof(cur)) || !cur[0]) return false;
        // Strip any existing outfit suffix to recover the base model dir.
        char base[64];
        copystring(base, cur, sizeof(base));
        for(int i = 0; outfitsuffixes[i]; i++)
        {
            size_t sl = strlen(outfitsuffixes[i]), bl = strlen(base);
            if(bl > sl && !strcmp(base + bl - sl, outfitsuffixes[i])) { base[bl - sl] = '\0'; break; }
        }
        char nm[64];
        if(suffix && suffix[0]) { copystring(nm, base, sizeof(nm)); concatstring(nm, suffix); }
        else copystring(nm, base, sizeof(nm));
        if(!setmodel(name, nm)) return false;
        if(outmodel && maxout > 0) copystring(outmodel, nm, maxout);
        return true;
    }
    // Local character creation (solo/offline path): the name check is
    // the local DB's PRIMARY KEY — the INSERT fails when the name is
    // taken. No-login (v0.1.162): the account-scoped branches are gone;
    // the cap counts every real (non-bot, non-pool) row in the local DB.
    bool charcreate(const char *name, const char *archetype, const char *model)
    {
        if(!name || !name[0] || strlen(name) > 32) return false;
        sqlite3 *cdb = chardb_open();
        if(!cdb) return false;
        // Enforce the 3-slot cap on REAL characters only (test-fixes
        // follow-up, Nov 3, Ed: bot rows consumed the cap). Bot rows are
        // real rows in this table, so the old COUNT(*) blocked creation
        // whenever any bot rows existed, even when select showed empty
        // slots. Same pool filter as charlist, so the two agree.
        // Nov 13: also exclude rows flagged bot=1 (the durable filter);
        // the name-pool check stays for legacy/shared rows. Falls back
        // to the plain query on a pre-migration DB.
        sqlite3_stmt *st = NULL;
        int count = 0;
        bool hasbot = false;
        if(sqlite3_prepare_v2(cdb, "SELECT name, bot FROM characters", -1, &st, NULL) == SQLITE_OK)
        {
            hasbot = true;
        }
        else
        {
            sqlite3_finalize(st); st = NULL;
            if(sqlite3_prepare_v2(cdb, "SELECT name FROM characters", -1, &st, NULL) != SQLITE_OK) st = NULL;
        }
        if(st)
        {
            while(sqlite3_step(st) == SQLITE_ROW)
            {
                const char *nm = (const char *)sqlite3_column_text(st, 0);
                if(hasbot && sqlite3_column_int(st, 1) != 0) continue;
                if(!charlist_isbot(nm)) count++;
            }
            sqlite3_finalize(st);
        }
        if(count >= 3) { sqlite3_close(cdb); return false; }
        bool ok = false;
        // v0.1.23: new chars start with 50 copper (STARTING_COPPER in rpg.h; literal here because SQL)
        if(sqlite3_prepare_v2(cdb, "INSERT INTO characters(name, level, xp, copper, archetype, appearance, created_at, last_seen) VALUES(?1, 1, 0, 50, ?2, ?3, ?4, ?4)", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 2, archetype ? archetype : "", -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 3, model ? model : "", -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)time(NULL));
            ok = sqlite3_step(st) == SQLITE_DONE;
            sqlite3_finalize(st);
        }
        sqlite3_close(cdb);
        return ok;
    }
    // Server-list mirror (Dec 18 2026, see rpg.h): upsert ONLY
    // archetype/appearance, no 3-row cap. Insert defaults fill the
    // rest (level 1, copper 0: display/cache row only, the server
    // row is the authority for progress and currency).
    bool charmirror(const char *name, const char *archetype, const char *model)
    {
        if(!name || !name[0] || strlen(name) > 32) return false;
        sqlite3 *cdb = chardb_open();
        if(!cdb) return false;
        bool ok = false;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(cdb, "INSERT INTO characters(name, archetype, appearance) VALUES(?1, ?2, ?3) "
                                   "ON CONFLICT(name) DO UPDATE SET "
                                   "archetype=CASE WHEN excluded.archetype<>'' THEN excluded.archetype ELSE characters.archetype END, "
                                   "appearance=CASE WHEN excluded.appearance<>'' THEN excluded.appearance ELSE characters.appearance END",
                              -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 2, archetype ? archetype : "", -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 3, model ? model : "", -1, SQLITE_TRANSIENT);
            ok = sqlite3_step(st) == SQLITE_DONE;
            sqlite3_finalize(st);
        }
        sqlite3_close(cdb);
        return ok;
    }
    bool charimport_owner(const char *name, int level, int xp, int copper, int embers, const char *archetype, const char *model, const char *hotbar, const char *clientid)
    {
        if(!name || !name[0] || strlen(name) > 32 || !clientid || !clientid[0] || charlist_isbot(name)) return false;
        // Delete tombstone (Dec 23 2026): this import is the
        // one-time migration for local-only characters. A name
        // deleted server-side must not be re-registered from a
        // stale local row (that resurrected JasonSlashzz the same
        // second the delete landed, via the charlist refresh).
        // Manual create clears the tombstone; import never does.
        {
            sqlite3 *tdb = chardb_open();
            if(!tdb) return false;
            bool tombstoned = char_tombstoned(tdb, name);
            sqlite3_close(tdb);
            if(tombstoned)
            {
                conoutf("rpg: local import of deleted character '%s' refused (tombstone)", name);
                return false;
            }
        }
        char owner[64]; owner[0] = '\0';
        if(charowner(name, owner, sizeof(owner)))
        {
            if(owner[0]) return !strcmp(owner, clientid); // mine: keep server progress; other's: conflict, never steal
            return claimchar_owner(clientid, name); // legacy unclaimed: claim as-is, do not overwrite
        }
        if(charcount_owner(clientid) >= 3) return false;
        if(level < 1) level = 1; if(level > MAX_LEVEL) level = MAX_LEVEL;
        if(xp < 0) xp = 0; if(xp > 100000000) xp = 100000000;
        if(copper < 0) copper = 0; if(copper > 1000000000) copper = 1000000000;
        if(embers < 0) embers = 0; if(embers > 1000000000) embers = 1000000000;
        const char *arch = archetype ? archetype : "";
        if(strcmp(arch, "Warrior") && strcmp(arch, "Ranger") && strcmp(arch, "Magi") && strcmp(arch, "Wizard") && strcmp(arch, "Sorceress")) arch = "";
        sqlite3 *cdb = chardb_open();
        if(!cdb) return false;
        bool ok = false;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(cdb, "INSERT INTO characters(name, level, xp, copper, embers, archetype, appearance, hotbar, created_at, last_seen, owner) VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?9, ?10)", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(st, 2, level);
            sqlite3_bind_int(st, 3, xp);
            sqlite3_bind_int(st, 4, copper);
            sqlite3_bind_int(st, 5, embers);
            sqlite3_bind_text(st, 6, arch, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 7, model ? model : "", -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 8, hotbar ? hotbar : "", -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 9, (sqlite3_int64)time(NULL));
            sqlite3_bind_text(st, 10, clientid, -1, SQLITE_TRANSIENT);
            ok = sqlite3_step(st) == SQLITE_DONE;
            sqlite3_finalize(st);
        }
        sqlite3_close(cdb);
        if(ok) conoutf("rpg: local character '%s' imported for client", name);
        return ok;
    }
    // Server-side character creation (v0.1.162, WoW-style name check):
    // the server checks the name against ITS player database and
    // registers the character there, owned by this client id. reason
    // 0 = created (or already owned: re-register is idempotent),
    // 1 = name taken ("not available"), 2 = 3-character cap reached.
    // The name PRIMARY KEY makes the check atomic: a lost race on the
    // same name fails the INSERT instead of creating a duplicate.
    int charcreate_owner(const char *name, const char *archetype, const char *model, const char *clientid, int &reason)
    {
        reason = 1;
        if(!name || !name[0] || strlen(name) > 32 || !clientid || !clientid[0]) return 0;
        // Already mine: idempotent success (a retried create after a
        // lost reply must not report the name as taken).
        char owner[64]; owner[0] = '\0';
        if(charowner(name, owner, sizeof(owner)) && owner[0] && !strcmp(owner, clientid))
        {
            // Already mine: any stale delete tombstone for the name
            // is moot — clear it so a later import/claim is not
            // refused for a character that legitimately exists.
            sqlite3 *tdb = chardb_open();
            if(tdb) { tombstone_clear(tdb, name); sqlite3_close(tdb); }
            reason = 0; return 1;
        }
        if(charcount_owner(clientid) >= 3) { reason = 2; return 0; }
        sqlite3 *cdb = chardb_open();
        if(!cdb) return 0;
        bool ok = false;
        sqlite3_stmt *st = NULL;
        // v0.1.23: new chars start with 50 copper (STARTING_COPPER in rpg.h; literal here because SQL)
        if(sqlite3_prepare_v2(cdb, "INSERT INTO characters(name, level, xp, copper, archetype, appearance, created_at, last_seen, owner) VALUES(?1, 1, 0, 50, ?2, ?3, ?4, ?4, ?5)", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 2, archetype ? archetype : "", -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 3, model ? model : "", -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)time(NULL));
            sqlite3_bind_text(st, 5, clientid, -1, SQLITE_TRANSIENT);
            ok = sqlite3_step(st) == SQLITE_DONE;
            sqlite3_finalize(st);
        }
        // Manual create is the one way a deleted name comes back
        // (Dec 23 2026): clear its tombstone so the recreated
        // character imports/claims normally from here on. Only on
        // success — a refused create (name taken / slots full)
        // must not lift the block on stale local imports.
        if(ok) tombstone_clear(cdb, name);
        sqlite3_close(cdb);
        if(ok) { reason = 0; return 1; }
        // INSERT failed: the name is taken (PRIMARY KEY) or the DB is
        // missing the owner column (pre-migration) — either way the
        // name is not available to this client right now.
        reason = 1;
        return 0;
    }
    // Wipe one character and all their rows from the given DB handle.
    // Shared by the local delete and the server-side owner delete.
    static void chardelete_rows(sqlite3 *cdb, const char *name)
    {
        const char *tables[] = { "characters", "rpg_inventory", "rpg_equipment", "rpg_quests", "rpg_buffs", "rpg_clan_members", "rpg_mutes", "rpg_blocks" };
        sqlite3_stmt *st = NULL;
        for(size_t i = 0; i < sizeof(tables)/sizeof(tables[0]); i++)
        {
            defformatstring(sql)("DELETE FROM %s WHERE %s=?", tables[i], !strcmp(tables[i], "characters") || !strcmp(tables[i], "rpg_clan_members") ? "name" : "owner");
            // rpg_clan_members uses name; others use name or owner
            if(!strcmp(tables[i], "rpg_inventory") || !strcmp(tables[i], "rpg_equipment") || !strcmp(tables[i], "rpg_quests"))
                formatstring(sql)("DELETE FROM %s WHERE name=?", tables[i]);
            else if(!strcmp(tables[i], "rpg_mutes") || !strcmp(tables[i], "rpg_blocks"))
                formatstring(sql)("DELETE FROM %s WHERE owner=? OR target=?", tables[i]);
            else
                formatstring(sql)("DELETE FROM %s WHERE name=?", tables[i]);
            if(sqlite3_prepare_v2(cdb, sql, -1, &st, NULL) == SQLITE_OK)
            {
                sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
                if(!strcmp(tables[i], "rpg_mutes") || !strcmp(tables[i], "rpg_blocks"))
                    sqlite3_bind_text(st, 2, name, -1, SQLITE_STATIC);
                stepdone(cdb, st, "chardelete");
                sqlite3_finalize(st);
            }
        }
        // if they were a clan leader, disbanding is complex; just remove (leader field may dangle - acceptable v1)
    }
    bool chardelete(const char *name)
    {
        if(!name || !name[0]) return false;
        sqlite3 *cdb = chardb_open();
        if(!cdb) return false;
        chardelete_rows(cdb, name);
        sqlite3_close(cdb);
        return true;
    }
    // Server-side character deletion (v0.1.162): the client sends the
    // delete request and the server removes the character from ITS
    // database, so the name becomes available again. Strict owner
    // match: only the client that owns the row may delete it (legacy
    // unclaimed rows are NOT deletable until claimed).
    bool chardelete_owner(const char *name, const char *clientid)
    {
        if(!name || !name[0] || !clientid || !clientid[0]) return false;
        char owner[64]; owner[0] = '\0';
        if(!charowner(name, owner, sizeof(owner))) return false;
        if(!owner[0] || strcmp(owner, clientid)) return false;
        sqlite3 *cdb = chardb_open();
        if(!cdb) return false;
        chardelete_rows(cdb, name);
        // Tombstone the name (Dec 23 2026) on the same handle,
        // before replying: the client's charlist refresh right
        // after this delete still offers its stale local row for
        // behind-scenes import, which used to re-register the
        // character the same second and the slot never freed.
        // Import/claim now refuse the name; a manual create
        // clears the tombstone, so the name is reusable by hand.
        tombstone_add(cdb, name, clientid);
        sqlite3_close(cdb);
        conoutf("rpg: character '%s' deleted, name available again", name);
        return true;
    }

    // --- accounts (protocol 280, Dec 12): online-only login ---
    // No SHA-256 util existed in the tree (crypto.cpp hashstring is
    // Tiger, for the master-auth challenge), so this is a small
    // self-contained SHA-256. Passwords: iterated SHA-256 over
    // salt+password. Reset code / session token: only hashes are
    // stored, the plain values are shown/sent once.
    struct acct_sha256
    {
        unsigned int h[8];
        unsigned long long len;
        unsigned char buf[64];
        int buflen;
        static unsigned int rotr(unsigned int x, int n) { return (x >> n) | (x << (32 - n)); }
        void init()
        {
            h[0]=0x6a09e667; h[1]=0xbb67ae85; h[2]=0x3c6ef372; h[3]=0xa54ff53a;
            h[4]=0x510e527f; h[5]=0x9b05688c; h[6]=0x1f83d9ab; h[7]=0x5be0cd19;
            len = 0; buflen = 0;
        }
        void block(const unsigned char *p)
        {
            static const unsigned int k[64] = {
                0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
                0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
                0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
                0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
                0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
                0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
                0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
                0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2 };
            unsigned int w[64];
            loopi(16) w[i] = ((unsigned int)p[i*4] << 24) | ((unsigned int)p[i*4+1] << 16) | ((unsigned int)p[i*4+2] << 8) | (unsigned int)p[i*4+3];
            for(int i = 16; i < 64; i++)
            {
                unsigned int s0 = rotr(w[i-15], 7) ^ rotr(w[i-15], 18) ^ (w[i-15] >> 3);
                unsigned int s1 = rotr(w[i-2], 17) ^ rotr(w[i-2], 19) ^ (w[i-2] >> 10);
                w[i] = w[i-16] + s0 + w[i-7] + s1;
            }
            unsigned int a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
            loopi(64)
            {
                unsigned int S1 = rotr(e,6) ^ rotr(e,11) ^ rotr(e,25);
                unsigned int ch = (e & f) ^ (~e & g);
                unsigned int t1 = hh + S1 + ch + k[i] + w[i];
                unsigned int S0 = rotr(a,2) ^ rotr(a,13) ^ rotr(a,22);
                unsigned int maj = (a & b) ^ (a & c) ^ (b & c);
                unsigned int t2 = S0 + maj;
                hh=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
            }
            h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
        }
        void update(const unsigned char *p, int n)
        {
            len += n;
            while(n > 0)
            {
                int take = 64 - buflen; if(take > n) take = n;
                memcpy(buf + buflen, p, take);
                buflen += take; p += take; n -= take;
                if(buflen == 64) { block(buf); buflen = 0; }
            }
        }
        void final(unsigned char out[32])
        {
            unsigned long long bits = len * 8;
            unsigned char pad = 0x80;
            update(&pad, 1); len -= 1; // padding is not message
            pad = 0;
            while(buflen != 56) { int before = buflen; update(&pad, 1); len -= 1; if(buflen == before) break; }
            unsigned char lb[8];
            loopi(8) lb[i] = (unsigned char)(bits >> (56 - i*8));
            // feed the length without counting it as message
            loopi(8)
            {
                buf[buflen++] = lb[i];
                if(buflen == 64) { block(buf); buflen = 0; }
            }
            loopi(8)
            {
                out[i*4] = (unsigned char)(h[i] >> 24);
                out[i*4+1] = (unsigned char)(h[i] >> 16);
                out[i*4+2] = (unsigned char)(h[i] >> 8);
                out[i*4+3] = (unsigned char)h[i];
            }
        }
    };
    static void acct_sha256_hex(const char *data, int datalen, char out[65])
    {
        acct_sha256 s; s.init();
        s.update((const unsigned char *)data, datalen);
        unsigned char digest[32]; s.final(digest);
        static const char *hexd = "0123456789abcdef";
        loopi(32) { out[i*2] = hexd[digest[i] >> 4]; out[i*2+1] = hexd[digest[i] & 15]; }
        out[64] = '\0';
    }
    // Iterated salted hash (hex). iters total SHA-256 rounds.
    static void acct_hash_iter(const char *salt, const char *secret, int iters, char out[65])
    {
        char buf[512];
        snprintf(buf, sizeof(buf), "%s:%s", salt ? salt : "", secret ? secret : "");
        acct_sha256_hex(buf, (int)strlen(buf), out);
        for(int i = 1; i < iters; i++)
        {
            char prev[65]; copystring(prev, out, sizeof(prev));
            acct_sha256_hex(prev, 64, out);
        }
    }
    static bool acct_cteq(const char *a, const char *b)
    {
        if(!a || !b) return false;
        size_t la = strlen(a), lb = strlen(b);
        unsigned int diff = (unsigned int)(la ^ lb);
        size_t n = la < lb ? la : lb;
        for(size_t i = 0; i < n; i++) diff |= (unsigned char)(a[i] ^ b[i]);
        return diff == 0 && la > 0;
    }
    // Random bytes for salts/tokens/reset codes: OS source first
    // (/dev/urandom, rand_s on Windows), engine PRNG+clock only as
    // a last resort so account creation never hard-fails.
    static void acct_random(unsigned char *out, int n)
    {
        int got = 0;
#ifdef _WIN32
        while(got < n)
        {
            unsigned int v = 0;
            if(rand_s(&v) != 0) break;
            for(int i = 0; i < 4 && got < n; i++) out[got++] = (unsigned char)(v >> (i*8));
        }
#else
        FILE *f = fopen("/dev/urandom", "rb");
        if(f) { got = (int)fread(out, 1, n, f); fclose(f); }
#endif
        while(got < n)
        {
            unsigned int v = (unsigned int)rnd(0x7fffffff) ^ (unsigned int)time(NULL) ^ (unsigned int)(got * 2654435761u);
            for(int i = 0; i < 4 && got < n; i++) out[got++] = (unsigned char)(v >> (i*8));
        }
    }
    static void acct_random_hex(char *out, int hexchars)
    {
        unsigned char bytes[32];
        int nbytes = (hexchars + 1) / 2;
        if(nbytes > (int)sizeof(bytes)) nbytes = (int)sizeof(bytes);
        acct_random(bytes, nbytes);
        static const char *hexd = "0123456789abcdef";
        loopi(hexchars) out[i] = hexd[(bytes[i/2] >> (i % 2 ? 0 : 4)) & 15];
        out[hexchars] = '\0';
    }
    // Accounts schema. A pre-v0.1.162 database may still carry the
    // MMO phase 2 accounts table (id PK, username UNIQUE, salt,
    // hash, created): that shape cannot hold the new columns
    // (hash is NOT NULL with no default), so it is renamed aside
    // untouched (accounts_legacy_v162) and the new table created.
    // Fresh/current databases take the CREATE + harmless ALTERs.
    static void acct_ensure_schema(sqlite3 *cdb)
    {
        if(!cdb) return;
        bool exists = false, haspasshash = false;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(cdb, "PRAGMA table_info(accounts)", -1, &st, NULL) == SQLITE_OK)
        {
            while(sqlite3_step(st) == SQLITE_ROW)
            {
                exists = true;
                const unsigned char *col = sqlite3_column_text(st, 1);
                if(col && !strcmp((const char *)col, "passhash")) haspasshash = true;
            }
            sqlite3_finalize(st);
        }
        if(exists && !haspasshash)
        {
            char *err = NULL;
            sqlite3_exec(cdb, "ALTER TABLE accounts RENAME TO accounts_legacy_v162", NULL, NULL, &err);
            if(err)
            {
                sqlite3_free(err); err = NULL;
                defformatstring(sql)("ALTER TABLE accounts RENAME TO accounts_legacy_v162_%d", (int)time(NULL));
                sqlite3_exec(cdb, sql, NULL, NULL, &err);
                sqlite3_free(err);
            }
            conoutf("rpg: legacy accounts table renamed aside, creating account table (protocol 280)");
        }
        char *err = NULL;
        sqlite3_exec(cdb,
            "CREATE TABLE IF NOT EXISTS accounts("
            "username TEXT PRIMARY KEY,"
            "salt TEXT NOT NULL,"
            "passhash TEXT NOT NULL,"
            "resetcode_hash TEXT NOT NULL DEFAULT '',"
            "token_hash TEXT NOT NULL DEFAULT '',"
            "token_expiry INTEGER NOT NULL DEFAULT 0,"
            "created INTEGER NOT NULL DEFAULT 0)",
            NULL, NULL, &err);
        sqlite3_free(err);
        const char *alters[] = {
            "ALTER TABLE accounts ADD COLUMN salt TEXT NOT NULL DEFAULT ''",
            "ALTER TABLE accounts ADD COLUMN passhash TEXT NOT NULL DEFAULT ''",
            "ALTER TABLE accounts ADD COLUMN resetcode_hash TEXT NOT NULL DEFAULT ''",
            "ALTER TABLE accounts ADD COLUMN token_hash TEXT NOT NULL DEFAULT ''",
            "ALTER TABLE accounts ADD COLUMN token_expiry INTEGER NOT NULL DEFAULT 0",
            "ALTER TABLE accounts ADD COLUMN created INTEGER NOT NULL DEFAULT 0",
            NULL
        };
        for(int i = 0; alters[i]; i++) { err = NULL; sqlite3_exec(cdb, alters[i], NULL, NULL, &err); sqlite3_free(err); }
    }
    // Shared accounts DB (Dec 13 BG login fix): world + battleground
    // instances are separate processes with separate per-instance
    // rpg.db files (BG copies are empty/stale by design, Step E).
    // Accounts must NOT live there: a token issued by the world was
    // unknown to the BG instance, so every BG redirect token login
    // failed badtoken and dumped the player at the login screen.
    // When SS_ACCOUNTS_DB is set, all instances open that one file
    // for account rows only; character state stays per-instance.
    // Unset (single server / client local import) keeps the legacy
    // accounts-in-rpg.db behaviour.
    static sqlite3 *acctdb_open()
    {
        const char *path = getenv("SS_ACCOUNTS_DB");
        if(!path || !path[0]) return chardb_open();
        sqlite3 *cdb = NULL;
        if(sqlite3_open(path, &cdb) != SQLITE_OK)
        {
            conoutf(CON_ERROR, "rpg: could not open shared accounts database '%s': %s", path, cdb ? sqlite3_errmsg(cdb) : "out of memory");
            if(cdb) sqlite3_close(cdb);
            return NULL;
        }
        sqlite3_busy_timeout(cdb, 5000);
        char *err = NULL;
        sqlite3_exec(cdb, "PRAGMA journal_mode=WAL", NULL, NULL, &err);
        sqlite3_free(err);
        return cdb;
    }
    static bool acct_valid_username(const char *user, char lower[32])
    {
        if(!user) return false;
        size_t n = strlen(user);
        if(n < 3 || n > 24) return false;
        loopi((int)n)
        {
            char c = user[i];
            bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
            if(!ok) return false;
            lower[i] = (c >= 'A' && c <= 'Z') ? c + 32 : c;
        }
        lower[n] = '\0';
        return true;
    }
    // Reset codes are shown grouped XXXX-XXXX-XXXX-XXXX (upper
    // hex); hashing uses the normalized form (no dashes, upper).
    static void acct_resetcode_plain(char out[20])
    {
        char hex[17]; acct_random_hex(hex, 16);
        loopi(16) if(hex[i] >= 'a' && hex[i] <= 'f') hex[i] -= 32;
        snprintf(out, 20, "%.4s-%.4s-%.4s-%.4s", hex, hex+4, hex+8, hex+12);
    }
    static void acct_resetcode_norm(const char *code, char out[64])
    {
        int n = 0;
        if(code) for(const char *p = code; *p && n < 63; p++)
        {
            char c = *p;
            if(c == '-' || c == ' ') continue;
            if(c >= 'a' && c <= 'z') c -= 32;
            out[n++] = c;
        }
        out[n] = '\0';
    }
    // Issue + store a fresh session token (30 days). Returns the
    // plain token in outtoken; only its hash is stored.
    static bool acct_issue_token(sqlite3 *cdb, const char *user, char *outtoken, int outtokenmax)
    {
        char token[65]; acct_random_hex(token, 64);
        char thash[65]; acct_sha256_hex(token, 64, thash);
        sqlite3_stmt *st = NULL;
        bool ok = false;
        if(sqlite3_prepare_v2(cdb, "UPDATE accounts SET token_hash=?1, token_expiry=?2 WHERE username=?3", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, thash, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)time(NULL) + 30*24*3600);
            sqlite3_bind_text(st, 3, user, -1, SQLITE_TRANSIENT);
            ok = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(cdb) > 0;
            sqlite3_finalize(st);
        }
        if(ok && outtoken && outtokenmax > 0) copystring(outtoken, token, outtokenmax);
        return ok;
    }
    int account_login(int mode, const char *username, const char *secret, const char *extra, char *outuser, int outusermax, char *outtoken, int outtokenmax, char *outreset, int outresetmax, char *reason, int reasonmax)
    {
        if(outuser && outusermax > 0) outuser[0] = '\0';
        if(outtoken && outtokenmax > 0) outtoken[0] = '\0';
        if(outreset && outresetmax > 0) outreset[0] = '\0';
        if(reason && reasonmax > 0) copystring(reason, "servererror", reasonmax);
        char user[32];
        if(mode < 0 || mode > 3 || !acct_valid_username(username, user))
        {
            if(reason && reasonmax > 0) copystring(reason, "badusername", reasonmax);
            return 0;
        }
        if(!secret) secret = "";
        if(!extra) extra = "";
        if(strlen(secret) > 256 || strlen(extra) > 256)
        {
            if(reason && reasonmax > 0) copystring(reason, "badcredentials", reasonmax);
            return 0;
        }
        sqlite3 *cdb = acctdb_open();
        if(!cdb) return 0;
        acct_ensure_schema(cdb);
        // Load the row (if any).
        char salt[128] = "", passhash[128] = "", resethash[128] = "", tokenhash[128] = "";
        long long tokenexpiry = 0;
        bool found = false;
        {
            sqlite3_stmt *st = NULL;
            if(sqlite3_prepare_v2(cdb, "SELECT salt, passhash, resetcode_hash, token_hash, token_expiry FROM accounts WHERE username=?1", -1, &st, NULL) == SQLITE_OK)
            {
                sqlite3_bind_text(st, 1, user, -1, SQLITE_TRANSIENT);
                if(sqlite3_step(st) == SQLITE_ROW)
                {
                    found = true;
                    const unsigned char *v;
                    v = sqlite3_column_text(st, 0); copystring(salt, v ? (const char *)v : "", sizeof(salt));
                    v = sqlite3_column_text(st, 1); copystring(passhash, v ? (const char *)v : "", sizeof(passhash));
                    v = sqlite3_column_text(st, 2); copystring(resethash, v ? (const char *)v : "", sizeof(resethash));
                    v = sqlite3_column_text(st, 3); copystring(tokenhash, v ? (const char *)v : "", sizeof(tokenhash));
                    tokenexpiry = sqlite3_column_int64(st, 4);
                }
                sqlite3_finalize(st);
            }
            else { sqlite3_close(cdb); return 0; }
        }
        int result = 0;
        if(mode == 1) // create account
        {
            if(strlen(secret) < 6) { if(reason && reasonmax > 0) copystring(reason, "weakpassword", reasonmax); }
            else if(found) { if(reason && reasonmax > 0) copystring(reason, "usertaken", reasonmax); }
            else
            {
                char newsalt[33]; acct_random_hex(newsalt, 32);
                char newpass[65]; acct_hash_iter(newsalt, secret, 100000, newpass);
                char plaincode[20]; acct_resetcode_plain(plaincode);
                char norm[64]; acct_resetcode_norm(plaincode, norm);
                char newreset[65]; acct_hash_iter(newsalt, norm, 10000, newreset);
                sqlite3_stmt *st = NULL;
                bool ok = false;
                if(sqlite3_prepare_v2(cdb, "INSERT INTO accounts(username, salt, passhash, resetcode_hash, token_hash, token_expiry, created) VALUES(?1, ?2, ?3, ?4, '', 0, ?5)", -1, &st, NULL) == SQLITE_OK)
                {
                    sqlite3_bind_text(st, 1, user, -1, SQLITE_TRANSIENT);
                    sqlite3_bind_text(st, 2, newsalt, -1, SQLITE_TRANSIENT);
                    sqlite3_bind_text(st, 3, newpass, -1, SQLITE_TRANSIENT);
                    sqlite3_bind_text(st, 4, newreset, -1, SQLITE_TRANSIENT);
                    sqlite3_bind_int64(st, 5, (sqlite3_int64)time(NULL));
                    ok = sqlite3_step(st) == SQLITE_DONE;
                    sqlite3_finalize(st);
                }
                if(ok && acct_issue_token(cdb, user, outtoken, outtokenmax))
                {
                    if(outreset && outresetmax > 0) copystring(outreset, plaincode, outresetmax);
                    result = 1;
                }
                else if(reason && reasonmax > 0) copystring(reason, ok ? "servererror" : "usertaken", reasonmax);
            }
        }
        else if(mode == 0) // password login
        {
            char calc[65];
            // Dummy iteration for a missing user keeps the timing
            // shape of a real check.
            acct_hash_iter(found ? salt : "00000000000000000000000000000000", secret, 100000, calc);
            if(found && acct_cteq(calc, passhash) && acct_issue_token(cdb, user, outtoken, outtokenmax)) result = 1;
            else if(reason && reasonmax > 0) copystring(reason, "badcredentials", reasonmax);
        }
        else if(mode == 2) // token login (battleground redirect reconnect)
        {
            char calc[65]; acct_sha256_hex(secret, (int)strlen(secret), calc);
            if(found && tokenhash[0] && tokenexpiry > (long long)time(NULL) && acct_cteq(calc, tokenhash)
               && acct_issue_token(cdb, user, outtoken, outtokenmax)) result = 1;
            else if(reason && reasonmax > 0) copystring(reason, "badtoken", reasonmax);
        }
        else if(mode == 3) // reset with code, extra = new password
        {
            if(strlen(extra) < 6) { if(reason && reasonmax > 0) copystring(reason, "weakpassword", reasonmax); }
            else
            {
                char norm[64]; acct_resetcode_norm(secret, norm);
                char calc[65];
                acct_hash_iter(found ? salt : "00000000000000000000000000000000", norm, 10000, calc);
                if(found && resethash[0] && acct_cteq(calc, resethash))
                {
                    char newpass[65]; acct_hash_iter(salt, extra, 100000, newpass);
                    char plaincode[20]; acct_resetcode_plain(plaincode);
                    char newnorm[64]; acct_resetcode_norm(plaincode, newnorm);
                    char newreset[65]; acct_hash_iter(salt, newnorm, 10000, newreset);
                    sqlite3_stmt *st = NULL;
                    bool ok = false;
                    if(sqlite3_prepare_v2(cdb, "UPDATE accounts SET passhash=?1, resetcode_hash=?2 WHERE username=?3", -1, &st, NULL) == SQLITE_OK)
                    {
                        sqlite3_bind_text(st, 1, newpass, -1, SQLITE_TRANSIENT);
                        sqlite3_bind_text(st, 2, newreset, -1, SQLITE_TRANSIENT);
                        sqlite3_bind_text(st, 3, user, -1, SQLITE_TRANSIENT);
                        ok = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(cdb) > 0;
                        sqlite3_finalize(st);
                    }
                    if(ok && acct_issue_token(cdb, user, outtoken, outtokenmax))
                    {
                        if(outreset && outresetmax > 0) copystring(outreset, plaincode, outresetmax);
                        result = 1;
                    }
                }
                else if(reason && reasonmax > 0) copystring(reason, "badresetcode", reasonmax);
            }
        }
        if(result && outuser && outusermax > 0) copystring(outuser, user, outusermax);
        sqlite3_close(cdb);
        return result;
    }
    bool account_logout(const char *username)
    {
        char user[32];
        if(!acct_valid_username(username, user)) return false;
        sqlite3 *cdb = acctdb_open();
        if(!cdb) return false;
        acct_ensure_schema(cdb);
        bool ok = false;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(cdb, "UPDATE accounts SET token_hash='', token_expiry=0 WHERE username=?1", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, user, -1, SQLITE_TRANSIENT);
            ok = sqlite3_step(st) == SQLITE_DONE;
            sqlite3_finalize(st);
        }
        sqlite3_close(cdb);
        return ok;
    }
    // Move this install's pre-account characters (owner = raw
    // client id) into the account, cap 3. Rows owned by anyone
    // else are never touched.
    int account_transfer_clientid(const char *clientid, const char *owner)
    {
        if(!clientid || !clientid[0] || !owner || !owner[0] || !strcmp(clientid, owner)) return 0;
        int count = charcount_owner(owner);
        if(count >= 3) return 0;
        sqlite3 *cdb = chardb_open();
        if(!cdb) return 0;
        char names[16][64]; int n = 0;
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(cdb, "SELECT name FROM characters WHERE owner=?1 AND bot=0 ORDER BY last_seen DESC", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_text(st, 1, clientid, -1, SQLITE_TRANSIENT);
            while(n < 16 && sqlite3_step(st) == SQLITE_ROW)
            {
                const unsigned char *nm = sqlite3_column_text(st, 0);
                if(nm && !charlist_isbot((const char *)nm)) copystring(names[n++], (const char *)nm, 64);
            }
            sqlite3_finalize(st);
        }
        int moved = 0;
        loopi(n)
        {
            if(count >= 3) break;
            sqlite3_stmt *up = NULL;
            if(sqlite3_prepare_v2(cdb, "UPDATE characters SET owner=?1 WHERE name=?2 AND owner=?3 AND bot=0", -1, &up, NULL) == SQLITE_OK)
            {
                sqlite3_bind_text(up, 1, owner, -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(up, 2, names[i], -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(up, 3, clientid, -1, SQLITE_TRANSIENT);
                if(sqlite3_step(up) == SQLITE_DONE && sqlite3_changes(cdb) > 0) { moved++; count++; }
                sqlite3_finalize(up);
            }
        }
        sqlite3_close(cdb);
        if(moved) conoutf("rpg: transferred %d character(s) from client id to account", moved);
        return moved;
    }

    // --- quest engine v2: client presentation caches (never authoritative) ---
    // One entry per quest the server has told us about. The tracker shows the
    // lowest-id active quest; the journal (J key) lists all of them.
    struct clquest { int state; int kills; int need; int pool; char objtext[160]; };
    static std::map<int, clquest> clquests;
    void rpg_buildjournal(); // defined with the journal view below
    void setclientquest(int qid, int state, int kills, int need, int pool)
    {
        clquest &c = clquests[qid];
        c.state = state; c.kills = kills; c.need = need; c.pool = pool;
        rpg_buildjournal(); // keep an open journal live (abandon result)
    }
    void setclientquesttext(int qid, const char *text)
    {
        if(!text) return;
        copystring(clquests[qid].objtext, text, sizeof(clquests[qid].objtext));
        rpg_buildjournal();
    }
    // --- bundle (Oct 28): HUD buff display, client presentation cache ---
    // One entry per active buff type the server has told us about (attr ->
    // server-clock expiry + magnitude). Never authoritative; the server syncs
    // on use, expiry, and every map change, and clears server-side on logout
    // (so a reconnect + map load re-syncs empty and the row clears).
    // v0.1.37: magnitude stored alongside expiry for the buff-row tooltip.
    struct clbuff { int expires; int mag; };
    static std::map<int, clbuff> clbuffs;
    void setclientbuff(int attr, int expires, int mag) { if(attr >= 0) { clbuff b; b.expires = expires; b.mag = mag; clbuffs[attr] = b; } }
    void clearclientbuffs() { clbuffs.clear(); }
    int clientbufflist(int *attrs, int *exps, int *mags, int max)
    {
        if(!attrs || !exps || max <= 0) return 0;
        int now = (int)time(NULL), n = 0;
        for(std::map<int, clbuff>::iterator it = clbuffs.begin(); it != clbuffs.end();)
        {
            if(now >= it->second.expires) { clbuffs.erase(it++); continue; } // expired: drop locally, server sync follows
            if(n >= max) break;
            attrs[n] = it->first; exps[n] = it->second.expires; if(mags) mags[n] = it->second.mag; n++;
            ++it;
        }
        return n;
    }
    bool getclientquest(int &qid, int &state, int &kills, int &need)
    {
        // Tracked quest: the lowest-id quest with an in-progress (non-final) stage.
        for(std::map<int, clquest>::iterator it = clquests.begin(); it != clquests.end(); ++it)
        {
            const questdef *qd = questdefbyid(it->first);
            if(!qd) continue;
            if(it->second.state > 0 && it->second.state != qd->finalstage)
            {
                qid = it->first; state = it->second.state;
                kills = it->second.kills; need = it->second.need;
                return true;
            }
        }
        return false;
    }
    int getclientquests(int *qids, int *states, int *kills, int *needs, int max)
    {
        // Multi-quest tracker (Nov 1, ported from .43): the SAME in-progress rule as
        // getclientquest, but collect up to max instead of returning the
        // first. clquests is a std::map keyed by quest id, so iteration
        // is lowest-id first — the same order the old single-quest
        // lookup showed. Arrays are filled 0..n-1 only; n never exceeds
        // max, so no overrun. getclientquest itself is untouched (NPC
        // hover states and other single-quest uses keep calling it).
        if(!qids || !states || !kills || !needs || max <= 0) return 0;
        int n = 0;
        for(std::map<int, clquest>::iterator it = clquests.begin(); it != clquests.end(); ++it)
        {
            const questdef *qd = questdefbyid(it->first);
            if(!qd) continue;
            if(it->second.state > 0 && it->second.state != qd->finalstage)
            {
                qids[n] = it->first; states[n] = it->second.state;
                kills[n] = it->second.kills; needs[n] = it->second.need;
                if(++n >= max) break;
            }
        }
        return n;
    }
    bool getclientquesttext(int qid, char *buf, int buflen)
    {
        std::map<int, clquest>::iterator it = clquests.find(qid);
        if(it == clquests.end() || !it->second.objtext[0]) return false;
        copystring(buf, it->second.objtext, buflen);
        return true;
    }
    int clientqueststate(int qid)
    {
        std::map<int, clquest>::iterator it = clquests.find(qid);
        return it == clquests.end() ? -1 : it->second.state;
    }
    int clientquestpool(int qid)
    {
        std::map<int, clquest>::iterator it = clquests.find(qid);
        return it == clquests.end() ? QUESTPOOL_NONE : it->second.pool;
    }
    bool isquestmobtarget(const char *monname)
    {
        if(!monname || !monname[0]) return false;
        for(std::map<int, clquest>::iterator it = clquests.begin(); it != clquests.end(); ++it)
        {
            const questdef *qd = questdefbyid(it->first);
            if(!qd) continue;
            if(it->second.state <= 0 || it->second.state == qd->finalstage) continue;
            const queststage *qs = queststageof(qd, it->second.state);
            const questobjective *ob = stageobj(qs, QOBJ_KILL);
            if(!ob) continue;
            if(!strcmp(ob->objarg, "any")) return true;
            if(!strcmp(ob->objarg, "champion"))
            {
                if(!strcmp(monname, CHAMPION_NAME)) return true;
                continue;
            }
            if(!strncmp(monname, ob->objarg, strlen(ob->objarg))) return true;
        }
        return false;
    }
    // --- radar combat tracking (Oct 21): client-side "in combat with" set ---
    // Keyed by monster clientnum (stable per spawn, visible to the radar's
    // client loop). Entries expire after REGEN_DELAY_MS with no new signal;
    // pruning happens on insert so the map can't grow over a long session.
    static std::map<int, int> combatmarks;
    void notecombatsignal(int clientnum)
    {
        if(clientnum < 0) return;
        combatmarks[clientnum] = lastmillis;
        for(std::map<int, int>::iterator it = combatmarks.begin(); it != combatmarks.end();)
        {
            if(lastmillis - it->second >= REGEN_DELAY_MS) { std::map<int, int>::iterator kill = it++; combatmarks.erase(kill); }
            else ++it;
        }
    }
    bool incombatwith(int clientnum)
    {
        std::map<int, int>::iterator it = combatmarks.find(clientnum);
        return it != combatmarks.end() && lastmillis - it->second < REGEN_DELAY_MS;
    }
    // --- J-key quest log: derived view (no new table) ---
    static std::vector<std::string> journalines;
    static void journaladdwrapped(const char *prefix, const char *text)
    {
        // Wrap at ~50 chars on word boundaries; continuation lines indent.
        // (Dec 11 journal layout pass: 58 chars at 0.6 scale spilled past
        // the steel frame's dark interior; 50 at 0.65 stays inside the
        // 34-FONTW column with padding and reads larger.)
        char line[256];
        const char *p = text;
        bool first = true;
        while(*p)
        {
            const char *pre = first ? prefix : "  ";
            size_t prelen = strlen(pre);
            size_t maxw = 50 > prelen ? 50 - prelen : 10;
            size_t len = strlen(p);
            if(len > maxw)
            {
                len = maxw;
                while(len > 0 && p[len] != ' ' && p[len] != '\0') len--;
                if(len == 0) len = maxw;
            }
            copystring(line, pre, sizeof(line));
            strncat(line, p, min(len, sizeof(line) - strlen(line) - 1));
            journalines.push_back(std::string(line));
            p += len;
            while(*p == ' ') p++;
            first = false;
        }
        if(first) journalines.push_back(std::string(prefix)); // empty text
    }
    static std::vector<int> journalactive; // qids, definition order
    static std::vector<journalrow> journalrows; // structured, Lua journal
    void rpg_buildjournal()
    {
        journalines.clear();
        journalactive.clear();
        journalrows.clear();
        journalines.push_back("=== Active Quests ===");
        bool anyactive = false, anydone = false;
        int nq = questdefcount();
        loopi(nq)
        {
            const questdef *qd = questdefbyindex(i);
            std::map<int, clquest>::iterator it = clquests.find(qd->qid);
            int st = (it == clquests.end()) ? -1 : it->second.state;
            if(st > 0 && st != qd->finalstage)
            {
                anyactive = true;
                journalactive.push_back(qd->qid);
                journalines.push_back(std::string(qd->name));
                const queststage *qs = queststageof(qd, st);
                string obj; obj[0] = '\0';
                if(it->second.objtext[0]) copystring(obj, it->second.objtext, sizeof(obj));
                else if(qs && it->second.need > 0)
                    formatstring(obj)("%d/%d", it->second.kills, it->second.need);
                char desc[512];
                formatstring(desc)("%s%s%s", qs ? qs->journal : "",
                    obj[0] ? " [" : "", obj[0] ? obj : "");
                if(obj[0]) strcat(desc, "]");
                journaladdwrapped("  ", desc);
            }
        }
        if(!anyactive) journalines.push_back("  (none)");
        journalines.push_back("=== Completed ===");
        loopi(nq)
        {
            const questdef *qd = questdefbyindex(i);
            std::map<int, clquest>::iterator it = clquests.find(qd->qid);
            int st = (it == clquests.end()) ? -1 : it->second.state;
            if(st == qd->finalstage)
            {
                anydone = true;
                char done[512];
                formatstring(done)("* %s - %s", qd->name, qd->donetext);
                journaladdwrapped("  ", done);
            }
        }
        if(!anydone) journaladdwrapped("  ", "(none)");
        // Structured rows for the Lua journal: Active, Available,
        // Completed. Pool comes from the server sync cache; state
        // derives the pool when no sync has landed yet (local world
        // before first sync), so active/completed never vanish.
        static const int poolorder[4] = { QUESTPOOL_ACTIVE, QUESTPOOL_AVAILABLE, QUESTPOOL_LOCKED, QUESTPOOL_COMPLETED };
        loopk(4)
        {
            loopi(nq)
            {
                const questdef *qd = questdefbyindex(i);
                std::map<int, clquest>::iterator it = clquests.find(qd->qid);
                int st = (it == clquests.end()) ? -1 : it->second.state;
                int pool = (it == clquests.end()) ? QUESTPOOL_NONE : it->second.pool;
                if(pool == QUESTPOOL_NONE)
                {
                    if(st > 0 && st != qd->finalstage) pool = QUESTPOOL_ACTIVE;
                    else if(st == qd->finalstage) pool = QUESTPOOL_COMPLETED;
                }
                if(pool != poolorder[k]) continue;
                journalrow row;
                memset(&row, 0, sizeof(row));
                row.qid = qd->qid; row.pool = pool; row.stage = st > 0 ? st : 0;
                row.have = it == clquests.end() ? 0 : it->second.kills;
                row.need = it == clquests.end() ? 0 : it->second.need;
                const queststage *qs = queststageof(qd, st > 0 ? st : 1);
                row.level = qd->level;
                if(row.need <= 0 && qs) loopj((int)qs->objectives.size()) row.need += qs->objectives[j].objcount;
                copystring(row.name, qd->name, sizeof(row.name));
                const npcdef *nd = qd->giver >= 0 ? npcat(qd->giver) : NULL;
                if(nd) copystring(row.giver, nd->name, sizeof(row.giver));
                if(pool == QUESTPOOL_ACTIVE)
                {
                    string obj; obj[0] = '\0';
                    if(it != clquests.end() && it->second.objtext[0])
                    {
                        copystring(obj, it->second.objtext, sizeof(obj));
                        char *r = obj, *w = obj; while(*r) { if(r[0] == 0x5c && r[1] == 'f' && r[2]) r += 3; else *w++ = *r++; } *w = 0; // strip \f codes (Lua journal showed "s 7...s")
                    }
                    else if(qs && row.need > 0) formatstring(obj)("%d/%d", row.have, row.need);
                    formatstring(row.detail)("%s%s%s%s", qs ? qs->journal : "",
                        obj[0] ? " [" : "", obj, obj[0] ? "]" : "");
                }
                else if(pool == QUESTPOOL_AVAILABLE || pool == QUESTPOOL_LOCKED)
                {
                    // First-stage journal line as the teaser; the
                    // giver rides the meta line, so no duplication.
                    // Locked rows name the gate (level/prerequisites),
                    // available rows preview the declared reward.
                    const queststage *first = queststageof(qd, 1);
                    copystring(row.detail, first ? first->journal : "", sizeof(row.detail));
                    string tail; tail[0] = '\0';
                    if(pool == QUESTPOOL_LOCKED)
                    {
                        formatstring(tail)(" [Requires level %d", qd->level);
                        loopj((int)qd->requires.size())
                        {
                            const questdef *rq = questdefbyid(qd->requires[j]);
                            if(rq && clientquestpool(rq->qid) != QUESTPOOL_COMPLETED)
                            { string b; formatstring(b)("%s, %s", tail, rq->name); copystring(tail, b, sizeof(tail)); }
                        }
                        strcat(tail, "]");
                    }
                    else if(qd->rewardxp > 0 || qd->rewardcopper > 0 || qd->rewarditem[0])
                    {
                        formatstring(tail)(" [Reward:");
                        if(qd->rewardxp > 0) { string b; formatstring(b)("%s %d XP", tail, qd->rewardxp); copystring(tail, b, sizeof(tail)); }
                        if(qd->rewardcopper > 0) { string b; formatstring(b)("%s %d copper", tail, qd->rewardcopper); copystring(tail, b, sizeof(tail)); }
                        if(qd->rewarditem[0]) { int iid = finditem(qd->rewarditem); string b;
                            // item names carry \f color codes; strip for journal text
                            string iname; copystring(iname, iid >= 0 ? item(iid).name : qd->rewarditem, sizeof(iname)); // plain name, no \f codes
                            { char *r = iname, *w = iname; while(*r) { if(r[0] == '\x5c' && r[1] == 'f' && r[2]) r += 3; else *w++ = *r++; } *w = '\0'; }
                            formatstring(b)("%s %dx %s", tail, qd->rewarditemcount, iname);
                            copystring(tail, b, sizeof(tail)); }
                        strcat(tail, "]");
                    }
                    if(tail[0]) strncat(row.detail, tail, sizeof(row.detail) - strlen(row.detail) - 1);
                }
                else
                    copystring(row.detail, qd->donetext, sizeof(row.detail));
                journalrows.push_back(row);
            }
        }
    }
    int rpg_journal_rows() { return (int)journalrows.size(); }
    const journalrow *rpg_journal_row(int i)
    {
        return (i >= 0 && i < (int)journalrows.size()) ? &journalrows[i] : NULL;
    }
    int rpg_journal_active() { return (int)journalactive.size(); }
    int rpg_journal_active_qid(int i)
    {
        return (i >= 0 && i < (int)journalactive.size()) ? journalactive[i] : -1;
    }
    int rpg_journal_lines() { return (int)journalines.size(); }
    void rpg_journal_line(int i, char *buf, int buflen)
    {
        if(i < 0 || i >= (int)journalines.size() || !buf || buflen <= 0) { if(buf && buflen > 0) buf[0] = '\0'; return; }
        copystring(buf, journalines[i].c_str(), buflen);
    }

    // --- social window v1 (.148): client-side cache (never authoritative) ---
    // Filled by N_RPG_SOCSYNC chunks (same clear + append pattern as
    // N_RPG_RECIPES: a 260-char `string` cannot hold a whole roster, so the
    // server sends an empty packet to clear, then <200-char chunks).
    struct soc_member { std::string name; int rank; std::string rankname; bool online; std::string zone; int level; std::string cls; std::string lastseen; std::string note; std::string onote; };
    struct soc_friend { std::string name; bool online; std::string zone; int level; std::string cls; std::string lastseen; };
    struct soc_rank { int rank; std::string name; int privs; };
    static std::vector<soc_member> soc_roster;
    static std::vector<soc_friend> soc_friends, soc_who;
    static std::vector<soc_rank> soc_ranks;
    static std::vector<std::string> soc_log, soc_ignore; // log: display lines; ignore: "name\x1fkind"
    static string soc_clanname, soc_clantag, soc_clanleader, soc_motd, soc_info;
    static int soc_clancount = 0, soc_clanonline = 0, soc_myprivs = 0;
    static int soc_tab = 0, soc_mode = 0, soc_sel = -1, soc_ranksel = -1;
    static bool soc_showoff = true, soc_control = false, soc_infoopen = false;
    static string soc_clanresult; // clan-create outcome for the window ("" = none)
    static int soc_clanresultok = 0;
    // Split one \x1f-field line into fields, preserving empty fields.
    // Returns the field count (max 10).
    static int soc_split(char *line, char *fields[], int maxfields)
    {
        int n = 0;
        char *cur = line;
        while(cur && n < maxfields)
        {
            char *sep = strchr(cur, '\x1f');
            if(sep) *sep = '\0';
            fields[n++] = cur;
            cur = sep ? sep + 1 : NULL;
        }
        return n;
    }
    static const char *soc_classcolor(const char *cls)
    {
        if(!cls) return "\f7";
        if(!strcmp(cls, "Ranger")) return "\f0"; // WoW hunter green
        if(!strcmp(cls, "Warrior")) return "\f6"; // WoW warrior tan (orange is closest)
        if(!strcmp(cls, "Magi")) return "\f1"; // WoW mage blue
        return "\f7";
    }
    // Visible roster row -> roster index (honours the show-offline toggle).
    static int soc_roster_vis(int visrow)
    {
        int v = -1;
        loopi((int)soc_roster.size())
        {
            if(!soc_showoff && !soc_roster[i].online) continue;
            v++;
            if(v == visrow) return i;
        }
        return -1;
    }
    void rpg_social_sync(int kind, const char *payload)
    {
        if(!payload) return;
        // Empty payload = clear this kind's list (chunk protocol).
        if(!payload[0])
        {
            switch(kind)
            {
                case 0: soc_roster.clear(); soc_clanname[0] = soc_clantag[0] = soc_clanleader[0] = soc_motd[0] = soc_info[0] = '\0'; soc_clancount = soc_clanonline = soc_myprivs = 0; break;
                case 1: soc_friends.clear(); break;
                case 2: soc_who.clear(); break;
                case 3: soc_log.clear(); break;
                case 4: soc_ranks.clear(); break;
                case 5: soc_ignore.clear(); break;
                case 6: soc_clanresult[0] = '\0'; soc_clanresultok = 0; break;
                default: break;
            }
            return;
        }
        char buf[512]; copystring(buf, payload, sizeof(buf));
        char *line = buf;
        while(line && *line)
        {
            char *nl = strchr(line, '\n');
            if(nl) *nl = '\0';
            char *f[10]; int nf = soc_split(line, f, 10);
            switch(kind)
            {
                case 0: // roster: header line, MOTD/INFO lines, member lines
                    if(soc_roster.empty() && !soc_clanname[0] && nf >= 6)
                    {
                        // Header: name, tag, leader, count, online, myprivs
                        // (MOTD/info ride their own lines below, so the
                        // header stays well under the 200-char chunk cap).
                        copystring(soc_clanname, f[0], sizeof(soc_clanname));
                        copystring(soc_clantag, f[1], sizeof(soc_clantag));
                        copystring(soc_clanleader, f[2], sizeof(soc_clanleader));
                        soc_clancount = atoi(f[3]);
                        soc_clanonline = atoi(f[4]);
                        soc_myprivs = atoi(f[5]);
                    }
                    else if(nf == 2 && !strcmp(f[0], "MOTD"))
                    {
                        copystring(soc_motd, f[1], sizeof(soc_motd));
                    }
                    else if(nf == 2 && !strcmp(f[0], "INFO"))
                    {
                        copystring(soc_info, f[1], sizeof(soc_info));
                    }
                    else if(nf >= 10)
                    {
                        // Member line: name, rank, rankname, online, zone,
                        // level, class, lastseen, note, onote. Rank name
                        // rides in the payload (not a client DB lookup) so
                        // the roster is self-contained on remote servers.
                        soc_member m; m.name = f[0]; m.rank = atoi(f[1]); m.rankname = f[2]; m.online = atoi(f[3]) != 0;
                        m.zone = f[4]; m.level = atoi(f[5]); m.cls = f[6]; m.lastseen = f[7];
                        m.note = f[8]; m.onote = f[9];
                        soc_roster.push_back(m);
                    }
                    break;
                case 1: // friends
                    if(nf >= 6)
                    {
                        soc_friend fr; fr.name = f[0]; fr.online = atoi(f[1]) != 0;
                        fr.zone = f[2]; fr.level = atoi(f[3]); fr.cls = f[4]; fr.lastseen = f[5];
                        soc_friends.push_back(fr);
                    }
                    break;
                case 2: // who
                    if(nf >= 6)
                    {
                        soc_friend fr; fr.name = f[0]; fr.online = atoi(f[1]) != 0;
                        fr.zone = f[2]; fr.level = atoi(f[3]); fr.cls = f[4]; fr.lastseen = f[5];
                        soc_who.push_back(fr);
                    }
                    break;
                case 3: // log: fields ago/actor/action/target -> display line
                    if(nf >= 4)
                    {
                        char disp[256];
                        if(f[3][0]) formatstring(disp)("[%s] %s %s %s", f[0], f[1], f[2], f[3]);
                        else formatstring(disp)("[%s] %s %s", f[0], f[1], f[2]);
                        soc_log.push_back(std::string(disp));
                    }
                    break;
                case 4: // ranks
                    if(nf >= 3)
                    {
                        soc_rank r; r.rank = atoi(f[0]); r.name = f[1]; r.privs = atoi(f[2]);
                        soc_ranks.push_back(r);
                    }
                    break;
                case 5: // ignore: "name\x1fkind"
                    if(nf >= 2) soc_ignore.push_back(std::string(line));
                    break;
                case 6: // clan-create result: "ok\x1fmessage"
                    if(nf >= 2) { soc_clanresultok = atoi(f[0]) ? 1 : 0; copystring(soc_clanresult, f[1], sizeof(soc_clanresult)); }
                    break;
                default: break;
            }
            line = nl ? nl + 1 : NULL;
        }
        // Selection stays valid: clamp it to the new row count.
        if(soc_sel >= rpg_social_rows(soc_tab)) soc_sel = -1;
        if(soc_ranksel >= (int)soc_ranks.size()) soc_ranksel = -1;
    }
    int rpg_social_tab() { return soc_tab; }
    // Dec 11 redesign verify: login clan-cache packet can miss (INCLAN 0
    // with roster synced), hiding the whole Clan pane. Roster header is
    // server-synced presentation data, so it is a safe fallback gate.
    bool rpg_social_inclan() { int id, rank; return getclientclan(id, rank, NULL, NULL) || soc_clanname[0]; }
    void rpg_social_clanresult(char *buf, int buflen, int *ok)
    {
        if(buf && buflen > 0) copystring(buf, soc_clanresult, buflen);
        if(ok) *ok = soc_clanresultok;
    }
    void rpg_social_settab(int tab) { if(tab >= 0 && tab <= 2) { soc_tab = tab; soc_sel = -1; soc_control = false; soc_infoopen = false; } }
    int rpg_social_mode() { return soc_mode; }
    void rpg_social_setmode(int mode) { if(mode == 0 || mode == 1) soc_mode = mode; }
    bool rpg_social_showoff() { return soc_showoff; }
    void rpg_social_setshowoff(bool on) { soc_showoff = on; soc_sel = -1; }
    bool rpg_social_control() { return soc_control; }
    void rpg_social_setcontrol(bool on) { soc_control = on; if(on) soc_infoopen = false; }
    bool rpg_social_info() { return soc_infoopen; }
    void rpg_social_setinfo(bool on) { soc_infoopen = on; if(on) soc_control = false; }
    int rpg_social_sel() { return soc_sel; }
    void rpg_social_setsel(int idx) { soc_sel = (idx >= 0 && idx < rpg_social_rows(soc_tab)) ? idx : -1; }
    int rpg_social_rank_sel() { return soc_ranksel; }
    void rpg_social_setrank_sel(int idx) { soc_ranksel = (idx >= 0 && idx < (int)soc_ranks.size()) ? idx : -1; }
    int rpg_social_rows(int tab)
    {
        switch(tab)
        {
            case 0: return (int)soc_friends.size();
            case 1:
            {
                if(!soc_showoff)
                {
                    int n = 0;
                    loopi((int)soc_roster.size()) if(soc_roster[i].online) n++;
                    return n;
                }
                return (int)soc_roster.size();
            }
            case 2: return (int)soc_who.size();
            default: return 0;
        }
    }
    void rpg_social_cell(int tab, int row, int col, char *buf, int buflen)
    {
        if(!buf || buflen <= 0) return;
        buf[0] = '\0';
        string tmp;
        switch(tab)
        {
            case 0: // Friends: name | zone | lvl | class | last seen
            {
                if(row < 0 || row >= (int)soc_friends.size()) return;
                const soc_friend &fr = soc_friends[row];
                switch(col)
                {
                    case 0: formatstring(tmp)("%s%s", soc_classcolor(fr.cls.c_str()), fr.name.c_str()); copystring(buf, tmp, buflen); break;
                    case 1: copystring(buf, fr.zone.c_str(), buflen); break;
                    case 2: formatstring(buf)("%d", fr.level); break;
                    case 3: copystring(buf, fr.cls.c_str(), buflen); break;
                    case 4: copystring(buf, fr.lastseen.c_str(), buflen); break;
                    default: break;
                }
                return;
            }
            case 1: // Clan: mode 0 Name|Zone|Lvl|Class|Rank, mode 1 Name|Rank|Note|Last Online
            {
                int ri = soc_roster_vis(row);
                if(ri < 0) return;
                const soc_member &m = soc_roster[ri];
                if(soc_mode == 0)
                {
                    switch(col)
                    {
                        case 0: formatstring(tmp)("%s%s", soc_classcolor(m.cls.c_str()), m.name.c_str()); copystring(buf, tmp, buflen); break;
                        case 1: copystring(buf, m.zone.c_str(), buflen); break;
                        case 2: formatstring(buf)("%d", m.level); break;
                        case 3: copystring(buf, m.cls.c_str(), buflen); break;
                        case 4: copystring(buf, m.rankname.c_str(), buflen); break;
                        default: break;
                    }
                }
                else
                {
                    switch(col)
                    {
                        case 0: formatstring(tmp)("%s%s", soc_classcolor(m.cls.c_str()), m.name.c_str()); copystring(buf, tmp, buflen); break;
                        case 1: copystring(buf, m.rankname.c_str(), buflen); break;
                        case 2: copystring(buf, m.note.c_str(), buflen); break;
                        case 3: copystring(buf, m.lastseen.c_str(), buflen); break;
                        default: break;
                    }
                }
                return;
            }
            case 2: // Who: name | zone | lvl | class | (last seen unused)
            {
                if(row < 0 || row >= (int)soc_who.size()) return;
                const soc_friend &fr = soc_who[row];
                switch(col)
                {
                    case 0: formatstring(tmp)("%s%s", soc_classcolor(fr.cls.c_str()), fr.name.c_str()); copystring(buf, tmp, buflen); break;
                    case 1: copystring(buf, fr.zone.c_str(), buflen); break;
                    case 2: formatstring(buf)("%d", fr.level); break;
                    case 3: copystring(buf, fr.cls.c_str(), buflen); break;
                    default: break;
                }
                return;
            }
            default: break;
        }
    }
    // Truncate to maxlen visible chars, ".." when cut (dst needs maxlen+1).
    static void soc_trunc(char *dst, const char *src, int maxlen)
    {
        if(!dst || maxlen <= 0) return;
        dst[0] = '\0';
        if(!src) return;
        int n = (int)strlen(src);
        if(n <= maxlen) { copystring(dst, src, maxlen + 1); return; }
        if(maxlen < 3) maxlen = 3;
        memcpy(dst, src, maxlen - 2);
        dst[maxlen - 2] = '.';
        dst[maxlen - 1] = '.';
        dst[maxlen] = '\0';
    }
    void rpg_social_row(int tab, int row, char *buf, int buflen)
    {
        if(!buf || buflen <= 0) return;
        buf[0] = '\0';
        char zone[13], note[21], rank[10];
        switch(tab)
        {
            case 0: // Friends: name, level, class, last seen
            {
                if(row < 0 || row >= (int)soc_friends.size()) return;
                const soc_friend &fr = soc_friends[row];
                formatstring(buf)("%s%s%-16s %3d  %-7s  %s", fr.online ? "\f0+ " : "\f4- ",
                    soc_classcolor(fr.cls.c_str()), fr.name.c_str(), fr.level, fr.cls.c_str(), fr.lastseen.c_str());
                return;
            }
            case 1: // Clan: mode 0 Name|Zone|Lvl|Class, mode 1 Name|Rank|Note|Last Online
            {
                int ri = soc_roster_vis(row);
                if(ri < 0) return;
                const soc_member &m = soc_roster[ri];
                if(soc_mode == 0)
                {
                    soc_trunc(zone, m.zone.c_str(), 12);
                    formatstring(buf)("%s%s%-16s %-12s %3d  %-7s", m.online ? "\f0+ " : "\f4- ",
                        soc_classcolor(m.cls.c_str()), m.name.c_str(), zone, m.level, m.cls.c_str());
                }
                else
                {
                    soc_trunc(rank, m.rankname.c_str(), 9);
                    soc_trunc(note, m.note.c_str(), 20);
                    formatstring(buf)("%s%s%-16s %-9s %-20s %s", m.online ? "\f0+ " : "\f4- ",
                        soc_classcolor(m.cls.c_str()), m.name.c_str(), rank, note, m.lastseen.c_str());
                }
                return;
            }
            case 2: // Who: name, zone, level, class
            {
                if(row < 0 || row >= (int)soc_who.size()) return;
                const soc_friend &fr = soc_who[row];
                soc_trunc(zone, fr.zone.c_str(), 12);
                formatstring(buf)("%s%s%-16s %-12s %3d  %-7s", fr.online ? "\f0+ " : "\f4- ",
                    soc_classcolor(fr.cls.c_str()), fr.name.c_str(), zone, fr.level, fr.cls.c_str());
                return;
            }
            default: break;
        }
    }
    void rpg_social_rowheader(int tab, char *buf, int buflen)
    {
        if(!buf || buflen <= 0) return;
        buf[0] = '\0';
        switch(tab)
        {
            case 0: copystring(buf, "Name             Lvl  Class    Last Seen", buflen); break;
            case 1:
                if(soc_mode == 0) copystring(buf, "Name             Zone         Lvl  Class", buflen);
                else copystring(buf, "Name             Rank      Note                 Last Online", buflen);
                break;
            case 2: copystring(buf, "Name             Zone         Lvl  Class", buflen); break;
            default: break;
        }
    }
    void rpg_social_claninfo(char *name, int nlen, char *tag, int tlen, char *leader, int llen, char *motd, int mlen, char *info, int ilen, int *count, int *online, int *myprivs)
    {
        if(name && nlen > 0) copystring(name, soc_clanname, nlen);
        if(tag && tlen > 0) copystring(tag, soc_clantag, tlen);
        if(leader && llen > 0) copystring(leader, soc_clanleader, llen);
        // Layout (Ed, Nov 25: text must fit the frame): the MOTD (128) and
        // clan info (120) are unbounded display lines, so a long one ran
        // past the right edge of the 44 FONTW column and stretched the
        // window. Truncate the DISPLAY copy to 40 chars (".." when cut);
        // the full text stays in soc_motd/soc_info and in the editable
        // fields, which are separate vars.
        if(motd && mlen > 0) { char tmp[129]; soc_trunc(tmp, soc_motd, 40); copystring(motd, tmp, mlen); }
        if(info && ilen > 0) { char tmp[121]; soc_trunc(tmp, soc_info, 40); copystring(info, tmp, ilen); }
        if(count) *count = soc_clancount;
        if(online) *online = soc_clanonline;
        if(myprivs) *myprivs = soc_myprivs;
    }
    int rpg_social_rankrows() { return (int)soc_ranks.size(); }
    void rpg_social_rankcell(int row, int col, char *buf, int buflen)
    {
        if(!buf || buflen <= 0) return;
        buf[0] = '\0';
        if(row < 0 || row >= (int)soc_ranks.size()) return;
        switch(col)
        {
            case 0: formatstring(buf)("%d", soc_ranks[row].rank); break;
            case 1: copystring(buf, soc_ranks[row].name.c_str(), buflen); break;
            case 2: formatstring(buf)("%d", soc_ranks[row].privs); break;
            default: break;
        }
    }
    int rpg_social_rankprivs_sel()
    {
        if(soc_ranksel < 0 || soc_ranksel >= (int)soc_ranks.size()) return 0;
        return soc_ranks[soc_ranksel].privs;
    }
    int rpg_social_logrows() { return (int)soc_log.size(); }
    void rpg_social_logline(int i, char *buf, int buflen)
    {
        if(!buf || buflen <= 0) return;
        buf[0] = '\0';
        if(i < 0 || i >= (int)soc_log.size()) return;
        copystring(buf, soc_log[i].c_str(), buflen);
    }
    int rpg_social_ignorerows() { return (int)soc_ignore.size(); }
    void rpg_social_ignorecell(int row, int col, char *buf, int buflen)
    {
        if(!buf || buflen <= 0) return;
        buf[0] = '\0';
        if(row < 0 || row >= (int)soc_ignore.size()) return;
        // Stored "name\x1fkind": split without mutating the cached string.
        const std::string &line = soc_ignore[row];
        size_t sep = line.find('\x1f');
        if(col == 0) copystring(buf, line.substr(0, sep).c_str(), buflen);
        else if(col == 1 && sep != std::string::npos) copystring(buf, line.substr(sep + 1).c_str(), buflen);
    }
    void rpg_social_selinfo(char *name, int nlen, int *rank, char *rankname, int rnlen, int *online, int *level, char *cls, int clen, char *zone, int zlen, char *lastseen, int llen, char *note, int notelen, char *onote, int olen)
    {
        if(name && nlen > 0) name[0] = '\0';
        if(rank) *rank = -1;
        if(rankname && rnlen > 0) rankname[0] = '\0';
        if(online) *online = 0;
        if(level) *level = 0;
        if(cls && clen > 0) cls[0] = '\0';
        if(zone && zlen > 0) zone[0] = '\0';
        if(lastseen && llen > 0) lastseen[0] = '\0';
        if(note && notelen > 0) note[0] = '\0';
        if(onote && olen > 0) onote[0] = '\0';
        if(soc_sel < 0) return;
        if(soc_tab == 0)
        {
            if(soc_sel >= (int)soc_friends.size()) return;
            const soc_friend &fr = soc_friends[soc_sel];
            if(name) copystring(name, fr.name.c_str(), nlen);
            if(online) *online = fr.online ? 1 : 0;
            if(level) *level = fr.level;
            if(cls) copystring(cls, fr.cls.c_str(), clen);
            if(zone) copystring(zone, fr.zone.c_str(), zlen);
            if(lastseen) copystring(lastseen, fr.lastseen.c_str(), llen);
        }
        else if(soc_tab == 1)
        {
            int ri = soc_roster_vis(soc_sel);
            if(ri < 0) return;
            const soc_member &m = soc_roster[ri];
            if(name) copystring(name, m.name.c_str(), nlen);
            if(rank) *rank = m.rank;
            if(online) *online = m.online ? 1 : 0;
            if(level) *level = m.level;
            if(cls) copystring(cls, m.cls.c_str(), clen);
            if(zone) copystring(zone, m.zone.c_str(), zlen);
            if(lastseen) copystring(lastseen, m.lastseen.c_str(), llen);
            if(note) copystring(note, m.note.c_str(), notelen);
            if(onote) copystring(onote, m.onote.c_str(), olen);
            if(rankname) copystring(rankname, m.rankname.c_str(), rnlen);
        }
        else if(soc_tab == 2)
        {
            if(soc_sel >= (int)soc_who.size()) return;
            const soc_friend &fr = soc_who[soc_sel];
            if(name) copystring(name, fr.name.c_str(), nlen);
            if(online) *online = fr.online ? 1 : 0;
            if(level) *level = fr.level;
            if(cls) copystring(cls, fr.cls.c_str(), clen);
            if(zone) copystring(zone, fr.zone.c_str(), zlen);
            if(lastseen) copystring(lastseen, fr.lastseen.c_str(), llen);
        }
    }
    bool rpg_social_can(int priv)
    {
        return (soc_myprivs & priv) != 0;
    }
    void rpg_social_dump()
    {
        conoutf("rpg_social: clan '%s' [%s] leader %s members %d (%d online) myprivs %d motd '%s'",
            soc_clanname, soc_clantag, soc_clanleader, soc_clancount, soc_clanonline, soc_myprivs, soc_motd);
        loopi((int)soc_roster.size())
            conoutf("rpg_social: roster[%d] %s rank %d %s %s lvl %d %s last '%s' note '%s' onote '%s'",
                i, soc_roster[i].name.c_str(), soc_roster[i].rank, soc_roster[i].online ? "online" : "offline",
                soc_roster[i].zone.c_str(), soc_roster[i].level, soc_roster[i].cls.c_str(),
                soc_roster[i].lastseen.c_str(), soc_roster[i].note.c_str(), soc_roster[i].onote.c_str());
        loopi((int)soc_friends.size())
            conoutf("rpg_social: friend[%d] %s %s %s lvl %d %s last '%s'",
                i, soc_friends[i].name.c_str(), soc_friends[i].online ? "online" : "offline",
                soc_friends[i].zone.c_str(), soc_friends[i].level, soc_friends[i].cls.c_str(), soc_friends[i].lastseen.c_str());
        loopi((int)soc_who.size())
            conoutf("rpg_social: who[%d] %s %s lvl %d %s",
                i, soc_who[i].name.c_str(), soc_who[i].zone.c_str(), soc_who[i].level, soc_who[i].cls.c_str());
        loopi((int)soc_ranks.size())
            conoutf("rpg_social: rank[%d] '%s' privs %d", soc_ranks[i].rank, soc_ranks[i].name.c_str(), soc_ranks[i].privs);
        loopi((int)soc_log.size()) conoutf("rpg_social: log[%d] %s", i, soc_log[i].c_str());
        loopi((int)soc_ignore.size()) conoutf("rpg_social: ignore[%d] %s", i, soc_ignore[i].c_str());
    }
}
