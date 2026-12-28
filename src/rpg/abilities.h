// Shattered Shield RPG — ability layer v1 (milestone step 3).
//
// Data-driven ability table: the single obvious place for ability tuning.
// The server is authoritative — cooldowns, mana costs and damage all live
// here and are enforced server-side. The client only ASKS to cast
// (ability id + client-advisory yaw); it never supplies damage, cooldown
// or resource values.
#pragma once

namespace rpg
{
    struct abilitydef
    {
        const char *key;   // stable id, used in logs and console
        const char *name;  // display name
        int cooldownms;    // server-enforced cooldown between successful casts
        int manacost;      // mana cost (0 = free)
        float range;       // max target distance, world units
        int damage;        // base damage, applied through the engine damage path
        bool melee;        // true: front-cone target check; false: line-of-sight check
        const char *damagetype; // data only (behavior later): "slash", "spark" ...
        int delivery;      // DELIVERY_INSTANT or DELIVERY_PROJECTILE (below)
        const char *projectile; // visual style for projectiles: "arcane", "ice", "arrow", or NULL
        const char *reqclass;   // class gate (Oct 21): NULL = universal (all classes);
                                // otherwise a space-separated list of allowed archetype
                                // display names, e.g. "Magi", "Warrior", "Ranger".
        const char *desc;       // one-line description for the HUD tooltip + Spells tab
                                // (Nov 13): plain wording from the real ability data,
                                // no numbers (damage/mana/cooldown are shown as
                                // separate tooltip lines, so they cannot drift).
        const char *efk;        // Effekseer effect file, game-relative path
                                // (Flamestrike proof, Dec 8; Arcane Nova, Dec 9):
                                // NULL = no effect. Flamestrike (id 11) and
                                // Arcane Nova (id 10) set one for now.
    };

    const int DELIVERY_INSTANT = 0;    // damage applied at cast (existing)
    const int DELIVERY_PROJECTILE = 1; // target-following projectile (Oct 21):
                                       // range + LoS checked at release, then
                                       // tracks and lands; fizzles if target
                                       // dies first. Spark Bolt stays instant.
    const int DELIVERY_AOE_SELF = 2;   // Magi AoE (Nov 29): burst centred on
                                       // the caster, no aiming (Arcane Nova).
    const int DELIVERY_AOE_GROUND = 3; // Magi AoE (Nov 29): burst or zone at
                                       // a ground point the player places
                                       // (Flamestrike, Blizzard).
    const int DELIVERY_CONE = 4;       // Warrior trio (Nov 29): sweeping
                                       // cone attack — hits every valid
                                       // target in a frontal arc around the
                                       // caster (Sweeping Blow). No target
                                       // needed; the caster's facing yaw is
                                       // the cone axis (same 60-degree
                                       // half-angle as the melee front-cone
                                       // pick in rpg_findtarget).

    // --- damage-over-time (v0.1.8, Oct 22) ---
    // Applied server-side when a DoT ability's hit lands (instant or
    // projectile). Ticks are server-authoritative: the server owns the
    // per-target list and applies damage through the normal damage path,
    // so kills feed XP exactly like direct hits. Re-casting on a target
    // that already has this DoT REFRESHES the duration (no stacking).
    // tickdmg is the base per-tick damage; attr adds per-tick scaling
    // (attrscore(level, attr), -1 = flat). resist is data for the future
    // resist behavior (stats.h RESIST_*); it changes nothing yet.
    struct dotdef
    {
        int durationms;    // total DoT duration
        int tickms;        // ms between ticks
        int tickdmg;       // base damage per tick
        int attr;          // ATTR_* for per-tick scaling, -1 = flat
        const char *resist;// "poison", "bleed", ...
    };
    const dotdef *abilitydot(int id); // NULL when the ability has no DoT

    // --- area-of-effect (Nov 29, Magi AoE) ---
    // Side-table like dotdef: the AoE shape/timing for an ability, shared
    // by server (resolution, caps) and client (ring radius, telegraph).
    // radius is horizontal, world units; zheight is the vertical tolerance
    // around the point; delayms 0 = lands at cast; durationms 0 = single
    // burst, >0 = lingering zone ticking every tickms.
    struct aoedef
    {
        float radius;    // horizontal radius, world units
        float zheight;   // vertical tolerance around the point (e.g. 40)
        int   delayms;   // 0 = lands at cast; >0 = telegraph then land
        int   durationms;// 0 = single burst; >0 = lingering zone
        int   tickms;    // zone tick interval (ignored when durationms == 0)
        int   maxtargets;// cap per burst or per tick (nearest kept)
        int   falloffpct;// 0 = none; else edge damage reduced by this percent
        int   slowpct;   // 0 = none; else movement slow percent applied to
                         // targets in the zone each tick (Blizzard 3, Nov 29)
    };
    const aoedef *abilityaoe(int id); // NULL when the ability is not an AoE

    // --- movement slow on hit (Nov 29, Warrior trio) ---
    // Side-table like dotdef: an instant ability that slows its target
    // when the hit lands (applied in rpg_cast next to rpg_applydot, so
    // a dodged/parried/missed hit slows nothing). The slowpct picks
    // the bit in rpg_applyslow (3% WE_SLOWED, 5% WE_SLOWED_STRONG),
    // so it never stacks numerically with the other slows —
    // updateEffects applies the stronger one only.
    struct slowdef
    {
        int durationms; // how long the slow lasts (refreshed on re-hit)
        int slowpct;    // 3 or 5, matching RPG_SLOW_PCT / RPG_SLOW_STRONG_PCT
    };
    const slowdef *abilityslow(int id); // NULL when the ability applies no slow

    const int ABILITY_COUNT = 19; // 0-7 originals + 8 Quick Shot, 9 Quick Slash (v0.1.146 fillers) + 10 Arcane Nova, 11 Flamestrike, 12 Blizzard (Magi AoE, Nov 29) + 13 Crippling Shot, 14 Volley, 15 Heartseeker (Ranger trio, Nov 29) + 16 Shield Smash, 17 Concussive Blow, 18 Sweeping Blow (Warrior trio, Nov 29)

    // Melee: short range, free, fast cooldown.
    // Spell: long range, costs mana, slower cooldown.
    // Index 2 is the basic weapon swing (CLEANUP item 8): the generic
    // attack the right-click auto-attack loop uses. No mana, short
    // cooldown, damage = ability base (0) + weapon + Strength.
    const abilitydef &ability(int id); // id in [0, ABILITY_COUNT)
    // Godot list item 6 (Dec 11 2026): load data/rpg/abilities.cfg over the
    // compiled table (absent fields keep compiled values; any error keeps
    // the whole compiled table). Idempotent; called from loadcontent() on
    // both server and client. Returns true when data values are live.
    bool loadabilities();
    bool validability(int id);
    // v0.1.8: class ability list for the HUD and keybinds. Fills out[] with
    // ability ids in display order for the archetype ("Warrior", "Magi",
    // "Ranger"); returns count. Basic Attack (2) is intentionally excluded —
    // it's the right-click auto-attack, not a hotbar slot.
    int classabilities(const char *arch, int *out, int max);

    // --- mana model (session state only, NOT persisted — see BUILD-STEP-3.md) ---
    // Formulas live in stats.h (milestone step 5): stat_maxmana / stat_manaregen.
    int maxmana(int level);            // stat_maxmana: 60 + 10*level + 10*Wisdom
}
