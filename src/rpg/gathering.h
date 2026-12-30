// Shattered Shield RPG — gathering (mining first, Dec 29, Ed-approved).
//
// Generic gathering framework: shared world nodes that players compete
// for. Mining is the first skill; later skills (herbalism, woodcutting)
// add kinds + a skill id without new wire messages.
//
// Content: data/rpg/gather_<map>.cfg, one file per map, loaded at map
// change on BOTH client and server (same pattern as loadnpcs/loadspawns:
// the game layer calls loadgather(mapname) from changemap on the server
// and from the client map-change path). Node identity is the index in
// file order (0..count-1) and is stable as long as the file order is;
// append new nodes, never reorder. A map with no gather file simply has
// zero nodes (logged, not an error).
//
//   ss_gather_kind "<kind>" "<itemid>" "<model>" <skillreq> <xp> <swingms> <active> <respawnsec>
//   ss_gather_node "<kind>" <x> <y> <z> <yaw> <charges>
//
// kind: short id ("copper"); itemid: yielded item ("copper_ore");
// model: packages/models path ("mining/node_copper"); skillreq: soft
// gate (below it swings are slower and can fail, never a hard lock);
// xp: skill XP per successful swing; swingms: base swing time;
// active: how many nodes of this kind are live at once (rotating
// subset of the placed spawn points); respawnsec: delay before a
// depleted node may rotate back in. Node z is the FEET/ground height
// (measured from the map, like NPC/spawn positions).
//
// Server authority: the server owns active/charges/respawn state, the
// swing channel, yields, skill XP and quest credit. The client only
// renders nodes (active ones), prompts, and asks to gather. Refusals
// are always a plain notice to the player, never silent.
//
// ---- Wire protocol (protocol 291, appended before NUMSV) ----
// N_RPG_GATHER     c->s: nodeid int. Ask to start mining that node.
//                  Sending it again while channeling stops the channel
//                  (F toggles). Server validates everything.
// N_RPG_GATHERNODE s->c: nodeid, active (0/1), charges int. One node
//                  state change, or the full set on world entry (one
//                  message per node, inactive ones included, so the
//                  client can hide/show models + radar markers).
// N_RPG_GATHERACT  s->c: clientnum, nodeid, state, durationms, result.
//                  Broadcast near the node (drives remote swing anim +
//                  pickaxe). state: 0 stop/interrupt (duration 0,
//                  result 0; restore the equipped vwep), 1 swing
//                  started (duration = swing ms, result 0), 2 yield
//                  (result = item index | count<<16; duration = ms of
//                  the next swing, 0 = channel ended after this yield,
//                  -1 = bonus yield, channel state unchanged),
//                  3 swing failed on the soft skill gate (duration =
//                  next swing ms or 0, result 0).
// N_RPG_SKILL      s->c: skill, xp, level int. Owning client only, on
//                  world entry and after every XP gain. Skill ids:
//                  0 = mining (append-only).
// Pickaxe visual: while channeling, the server broadcasts the existing
// N_RPG_VWEP with "playermodels/vwep/pickaxe" for the miner and
// re-broadcasts the equipped weapon path on stop/interrupt/death/
// disconnect/map change. The pickaxe item itself is never equipped
// (ITEM_TOOL, no slot); it only has to be in the pack.
#pragma once

namespace rpg
{
    // Skill ids (wire + DB key suffix). Append-only.
    enum { SKILL_MINING = 0, SKILL_COUNT };
    const char *skillname(int skill); // "Mining", "" when bad
    // Level curve: cumulative XP to REACH level L is 20*L*(L-1)
    // (L2 40, L8 1120, L20 7600). Level is derived from stored XP,
    // never stored. Level 1 at 0 XP, uncapped by the curve itself.
    int skillxpforlevel(int level);
    int skilllevelforxp(int xp);

    // Tuning shared by client prompt + server validation so they agree.
    const float GATHER_RANGE = 32.0f;     // horizontal units to the node
    const float GATHER_RANGE_Z = 48.0f;   // |eye z - node z| allowance
    const float GATHER_MOVE_BREAK = 6.0f; // horizontal drift that interrupts
    const char *const GATHER_TOOL_ITEM = "pickaxe";
    const char *const GATHER_TOOL_VWEP = "playermodels/vwep/pickaxe";

    enum { MAXGATHERNODES = 128, MAXGATHERKINDS = 16 };
    struct gatherkind
    {
        char kind[32];    // "copper"
        char item[64];    // yielded item id "copper_ore"
        char model[128];  // "mining/node_copper"
        int skill;        // SKILL_* (mining for every kind today)
        int skillreq;     // soft gate level
        int xp;           // skill XP per successful swing
        int swingms;      // base swing duration
        int active;       // live subset size for this kind
        int respawnsec;   // depleted -> eligible to rotate back in
    };
    struct gathernode
    {
        int id;           // index in file order, the wire identity
        int kindidx;      // into the kind table
        float x, y, z;    // ground (feet) position on the map
        float yaw;        // facing degrees, engine yaw convention
        int charges;      // yields available when active (full)
    };

    // Load data/rpg/gather_<map>.cfg. Both sides, at map change.
    // Missing file = zero nodes, returns false (not an error; most maps
    // have no nodes). Parse/validation failure also leaves zero nodes
    // and logs loudly: a broken file must never leave a stale table
    // from the previous map live. Re-loading the same map is a no-op.
    bool loadgather(const char *mapname);
    const char *gather_loaded_map();
    int gathernodecount();
    const gathernode *gathernodeat(int id); // NULL when out of range
    const gatherkind *gatherkindat(int kindidx);
    const gatherkind *gatherkindof(const gathernode *node);

    // --- client presentation cache (never authoritative) ---
    // Filled by N_RPG_GATHERNODE / N_RPG_SKILL handlers. gatherstate
    // returns false when the server has not synced that node yet
    // (treat as inactive). Cleared by loadgather on map change.
    void gathersetnode(int id, int active, int charges);
    bool gatherstate(int id, int &active, int &charges);
    void gathersetskill(int skill, int xp, int level);
    bool gathergetskill(int skill, int &xp, int &level);
}
