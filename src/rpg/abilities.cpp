// Shattered Shield RPG — ability table, milestone step 3.
// Tune here; the server enforces everything below.

#include "abilities.h"
#include "stats.h"
#include <cstddef> // NULL
#include <cstring> // strcmp

namespace rpg
{
    static const abilitydef ABILITIES[ABILITY_COUNT] =
    {
        // key            name            cooldown  mana  range   dmg   melee  type       delivery             projectile
        // MANA TIERING (Nov 27, Ed): every ability costs mana, tiered by
        // damage on the Magi's scale (Arcane 8 / Spark 12 / Ice 15,
        // ~4-5 dmg per mana). Filler alone stays under the 6/s regen so
        // auto-attack never stalls; weaving every special on cooldown
        // drains the pool, so mana management matters for every class
        // the way it already did for Magi. Level-1 pool 80, regen 6/s
        // (stats.cpp); both grow with level and Wisdom.
        // Power Strike range is CENTER-TO-CENTER (client pre-check + server
        // validation both measure origin distance). Two characters in body
        // contact already stand ~7 units apart (model radii 3.5 + 3.5), and a
        // monster actively biting the player holds 7.5-13 in a pack (measured
        // in the real client: zombies 7.5-9.3, the radius-4.2 puglin at 13)
        // — so the original 5.5 could never connect against anything. 15
        // covers real fighting distance with margin and stays clearly melee
        // next to Spark Bolt's 45. (Playtest bug, Oct 20: "weapons do nothing"
        // — every prior proof had masked this with the test range bypasses.)
        { "powerstrike",  "Power Strike", 2000,     8,    15.0f, 35,   true,  "slash", DELIVERY_INSTANT,    NULL, "Warrior", "A powerful melee slash.", NULL },
        // MANA RETUNE Oct 22 (v0.1.8 fix 8): 25 -> 12. Level-1 pool is 80
        // (stat_maxmana base 40 -> 60): ~6.7 raw casts; the 3.5s Spark weave
        // (3.4 mana/s) sits under the 6/s regen, so steady casting is
        // sustainable while Ice dumps still drain the pool.
        { "sparkbolt",    "Spark Bolt",   3500,     12,   120.0f, 50,   false, "spark", DELIVERY_INSTANT,    NULL, "Magi", "A crackling spark bolt.", NULL },
        // CLEANUP item 8: the basic weapon swing behind right-click
        // auto-attack. damage 7 = flat base: the server melee formula
        // (base + weapon + Strength) yields 7 + weapon + Strength.
        // TUNING Oct 21 (user-approved): a weaponless level-1 fists
        // (0 + 0 + 1 = 1/tick) could never win starter hunts.
        { "basicattack",  "Basic Attack", 800,      2,    15.0f, 7,    true,  "slash", DELIVERY_INSTANT,    NULL, NULL, "A basic weapon swing.", NULL },
        // PROJECTILE SPELLS (Oct 21, Ed's request for wizard testing): the
        // first implementation of the RANGED DELIVERY DESIGN. Range + LoS are
        // checked at release exactly like Spark Bolt; the bolt then tracks
        // the target and lands — moving after release does not dodge; it
        // fizzles only if the target dies first. Numbers vs Spark Bolt
        // (25 mana / 3.5s / 50+2xKNOW, instant): Arcane is the spammable
        // workhorse (cheaper, faster, slightly softer, travel time is the
        // tradeoff); Ice is the heavy nuke (longer cooldown, bigger hit).
        // No slow/freeze v1 — damage + visuals only, keep it testable.
        { "arcanebolt",   "Arcane Bolt",  3000,     8,    120.0f, 45,   false, "arcane", DELIVERY_PROJECTILE, "arcane", "Magi", "An arcane bolt that tracks.", NULL },
        { "icebolt",      "Ice Bolt",     6000,     15,   120.0f, 65,   false, "ice",   DELIVERY_PROJECTILE, "ice", "Magi", "A heavy ice bolt that tracks.", NULL },
        // ARROW SHOT (Oct 21, Ed's "perfect world"): the ranger's ranged
        // attack. Uses the same DELIVERY_PROJECTILE system as the spells
        // (range + LoS at release, tracks target, fizzles if target dies) —
        // proving the delivery works for non-spell projectiles. Physical
        // damage: 40 + 2xDexterity (mirrors the spell formula's 2xKnowledge).
        // 8 mana, tiered like Arcane Bolt (40 dmg), 2.5s cooldown. Ranger-only.
        { "arrowshot",    "Arrow Shot",   2500,     8,    120.0f, 40,   false, "pierce", DELIVERY_PROJECTILE, "arrow", "Ranger", "A piercing arrow shot at range.", NULL },
        // VENOM SHOT (v0.1.8 fix 10): the ranger's second starting attack.
        // Poison arrow: upfront physical hit (Dex-scaled like Arrow Shot)
        // plus a 10s poison DoT (see abilitydot() below). 12 mana
        // (20 upfront + 60 DoT), 8s cooldown — an opener, not a spam button.
        { "poisonshot",   "Venom Shot",   8000,     12,   120.0f, 20,   false, "poison", DELIVERY_PROJECTILE, "arrow", "Ranger", "A poisoned arrow that wounds.", NULL },
        // REND (v0.1.8 fix 15): the warrior's second starting attack. Bleed
        // flavor of the same design: upfront melee hit (Strength-scaled)
        // plus a 10s bleed DoT. 12 mana (15 upfront + 60 DoT), 8s cooldown, melee range.
        { "rend",         "Rend",         8000,     12,   15.0f, 15,   true,  "bleed", DELIVERY_INSTANT,    NULL, "Warrior", "A slash that causes bleeding.", NULL },
        // QUICK SHOT / QUICK SLASH (v0.1.146): the fast filler attacks, one
        // per class, in hotbar slot 1 and tied to auto-attack. They fill the
        // rotation gap between the two slower specials. damagetype "quick":
        // base + weapon ONLY, no attribute scaling (see rpg_cast in
        // server.cpp) — with standard scaling the shared weapon+attribute
        // term would let the filler out-DPS the main attack at high level.
        // 1.2s cooldown, 3 mana for Quick Shot (2 for Quick Slash: melee
        // filler, 10 dmg vs 12). Quick Shot is the Release-only clip
        // (0.83s), which also gives the Ranger a ranged auto-attack
        // (range 120); before this, auto-attack was melee-only (Basic
        // Attack, range 15) so right-click at bow range did nothing.
        { "quickshot",    "Quick Shot",   1200,     3,    120.0f, 12,  false, "quick", DELIVERY_PROJECTILE, "arrow", "Ranger", "A fast arrow shot.", NULL },
        { "quickslash",   "Quick Slash",  1200,     2,    15.0f, 10,   true,  "quick", DELIVERY_INSTANT,    NULL, "Warrior", "A fast weapon slash.", NULL },
        // MAGI AoE (Nov 29, Ed): additive — the 3 existing Magi spells stay,
        // these 3 bring Magi to 6. Arcane Nova is the redesign of the doc's
        // Frost Nova (same numbers, arcane theme, purple); Flamestrike is
        // fire; Blizzard is frost. Mana tiering (.149): 20+25+30 = 75 of an
        // 80 pool at level 1, so all three back-to-back is impossible —
        // consistent with specials draining the pool.
        // Arcane Nova (id 10): self burst, radius 60, no aiming (DELIVERY_AOE_SELF).
        { "arcanenova",   "Arcane Nova",  12000,    20,   0.0f,   40,   false, "arcane", DELIVERY_AOE_SELF,   NULL, "Magi", "An arcane burst around you.", "packages/effects/magi/arcanenova.efkefc" },
        // Flamestrike (id 11): ground delayed burst, 1200ms telegraph, radius 40.
        // Plus a burn DoT (see abilitydot() below), same system as Rend's bleed.
        { "flamestrike",  "Flamestrike",  10000,    25,   120.0f, 70,   false, "fire",   DELIVERY_AOE_GROUND, NULL, "Magi", "A fiery blast at a chosen point.", "packages/effects/magi/flamestrike.efkefc" },
        // Blizzard (id 12): lingering zone, 20/tick for 8s, radius 50.
        // Plus a movement slow (see the server slow debuff), ~3% for 5s.
        { "blizzard",     "Blizzard",     20000,    30,   120.0f, 20,   false, "ice",    DELIVERY_AOE_GROUND, NULL, "Magi", "A freezing storm that lingers.", "packages/effects/magi/blizzard.efkefc" },
        // RANGER TRIO (Nov 29, Ed): additive — the 3 existing Ranger
        // shots stay, these 3 bring Ranger to 6 (5 single + 1 true AoE),
        // matching Magi's 6. Crippling Shot is the Ranger's ONE true AoE
        // (a zone that slows anyone stepping in, Ed's AoE definition);
        // Volley is single-target damage with an AoE visual (ring + rain
        // of arrows, but only one person hit); Heartseeker is the big
        // single-target finisher (renamed from Aimed Shot, a WoW name).
        // Mana tiering: 18+22+20 = 60 of an 80 pool at level 1, so all
        // three back-to-back is impossible — consistent with the Magi
        // AoE tiering (.149 balance).
        // Crippling Shot (id 13): rope-net ground zone, 8s, radius 40.
        // Ticks small damage + a ~5% slow (see the server slow debuff;
        // stronger than Blizzard's ~3%, same marginal scale).
        { "cripplingshot", "Crippling Shot", 15000,   18,   120.0f, 10,   false, "pierce", DELIVERY_AOE_GROUND, NULL, "Ranger", "A rope net that snares and slows.", NULL },
        // Volley (id 14): single-target damage with an AoE visual. Ground
        // placed like the Magi spells (ring cursor; selected target drops
        // it on them), 1000ms of arrows raining in, then the hit lands on
        // the ONE nearest target in the ring (maxtargets 1 in abilityaoe).
        { "volley",       "Volley",       18000,    22,   120.0f, 60,   false, "pierce", DELIVERY_AOE_GROUND, NULL, "Ranger", "Arrows rain down on one target.", NULL },
        // Heartseeker (id 15): big single-target finisher. Projectile
        // delivery (arrow, like Arrow Shot), 90 base — the hardest
        // single hit in the Ranger kit, 12s cooldown, 20 mana.
        { "heartseeker",  "Heartseeker",  12000,    20,   120.0f, 90,   false, "pierce", DELIVERY_PROJECTILE, "arrow", "Ranger", "A perfect shot that finds the heart.", NULL },
        // WARRIOR TRIO (Nov 29, Ed): additive — the 3 existing Warrior
        // attacks stay, these 3 bring Warrior to 6 on the hotbar
        // (Quick Slash, Power Strike, Rend + the trio; Basic Attack is
        // the right-click default, same as the Ranger), matching Magi's
        // 6 and Ranger's 6. Mana tiering: 20+22+24 = 66 of an 80 pool
        // at level 1, so all three back-to-back is impossible —
        // consistent with the Magi (75) and Ranger (60) trios.
        // Shield Smash (id 16): a shield bash with the Warrior's new
        // off-hand shield (Duskthorn Aegis, Iron Buckler). Melee
        // single-target, 45 base. No distinct shield-bash animation
        // yet: the Warrior rig is the 66-joint ranger_male rig, not
        // the Kevin 117-bone rig, so the Melee pack's AttackShield01
        // needs its own retarget job — it plays the existing sword
        // swing for now (flagged, not silently replaced).
        { "shieldsmash",  "Shield Smash", 12000,    20,   15.0f, 45,   true,  "slash", DELIVERY_INSTANT,    NULL, "Warrior", "A heavy bash with your shield.", NULL },
        // Concussive Blow (id 17): a stunning blow that leaves the
        // target dizzy and walking slow. MECHANIC (Ed): "just the slow
        // itself because they are dizzy" — NO hard stop, NO freeze;
        // the slow IS the effect, the dizziness is the flavor. 5%
        // for 5s (see abilityslow() below), the same strong bit as
        // Crippling Shot, so it never stacks with Blizzard's 3%.
        { "concussiveblow", "Concussive Blow", 15000, 22,   15.0f, 40,   true,  "slash", DELIVERY_INSTANT,    NULL, "Warrior", "Leaves foes dizzy and slow.", NULL },
        // Sweeping Blow (id 18): a wide sweeping attack with cone
        // damage — hits anything in front of the Warrior within range.
        // DELIVERY_CONE: 60-degree half-angle (120-degree arc, the
        // same front cone as the melee target pick), range 20,
        // max 6 targets nearest first (see rpg_castcone, server.cpp).
        // Same animation flag as Shield Smash: plays the existing
        // sword swing until the Melee pack clips are retargeted.
        { "sweepingblow", "Sweeping Blow", 18000,    24,   20.0f, 55,   true,  "slash", DELIVERY_CONE,      NULL, "Warrior", "Hits all foes ahead of you.", NULL },
    };

    // DoT definitions for the two v0.1.8 DoT attacks. 1s ticks x 10 = 10s.
    // Tick = base 5 + 1x primary attr: level-1 ranger (DEX 1) ticks 6, total
    // 60 over the duration vs 22 upfront (20 + 2xDEX); level-1 warrior (STR 1)
    // ticks 6, total 60 vs ~21 upfront (15 + weapon + STR). DoT total ~2.7x
    // the upfront hit: a strong opener that still needs follow-up against
    // 180-HP starter zombies. Refresh-on-recast, no stacking.
    const dotdef *abilitydot(int id)
    {
        static const dotdef venom = { 10000, 1000, 5, ATTR_DEXTERITY, "poison" };
        static const dotdef rend  = { 10000, 1000, 5, ATTR_STRENGTH,  "bleed"  };
        static const dotdef burn  = { 6000,  1000, 5, ATTR_KNOWLEDGE, "burn"   }; // Flamestrike burn (Nov 29, Ed): 6s, 1s ticks, Knowledge-scaled, same system as Rend
        if(id == 6) return &venom; // "poisonshot"
        if(id == 7) return &rend;  // "rend"
        if(id == 11) return &burn; // "flamestrike"
        return NULL;
    }

    // Slow-on-hit definitions (Nov 29, Warrior trio). Same side-table
    // pattern as the DoTs above: duration + percent, enforced by
    // rpg_applyslow (server.cpp). Concussive Blow: 5% for 5s — the
    // strong bit (WE_SLOWED_STRONG, like Crippling Shot), so it never
    // stacks numerically with Blizzard's 3% (updateEffects applies
    // the stronger one only). Refresh-on-re-hit, like the DoTs.
    const slowdef *abilityslow(int id)
    {
        static const slowdef concussive = { 5000, 5 }; // Concussive Blow (id 17): dizzy, walks slow
        if(id == 17) return &concussive;
        return NULL;
    }

    // AoE definitions for the three Magi AoE spells (Nov 29). Values are
    // the design-doc starting numbers, tune in playtest.
    const aoedef *abilityaoe(int id)
    {
        static const aoedef nova  = { 60.0f, 40.0f, 0,    0,    0,    8, 0, 0 }; // Arcane Nova: self burst
        static const aoedef strike = { 40.0f, 40.0f, 1200, 0,    0,    8, 0, 0 }; // Flamestrike: delayed ground burst
        static const aoedef blizz = { 50.0f, 40.0f, 0,    8000, 1000, 6, 0, 3 }; // Blizzard: lingering zone + 3% slow
        static const aoedef snare = { 40.0f, 40.0f, 0,    8000, 1000, 8, 0, 5 }; // Crippling Shot: rope-net zone + 5% slow (Ranger trio, Nov 29)
        static const aoedef volley = { 40.0f, 40.0f, 1000, 0,    0,    1, 0, 0 }; // Volley: 1s arrow rain, ONE target (maxtargets 1)
        if(id == 10) return &nova;
        if(id == 11) return &strike;
        if(id == 12) return &blizz;
        if(id == 13) return &snare;
        if(id == 14) return &volley;
        return NULL;
    }

    const abilitydef &ability(int id)
    {
        // Bounds guard (Nov 8, DoT crash hardening): ABILITIES has
        // ABILITY_COUNT entries and this used to index it unchecked.
        // A stale or corrupt ability id (e.g. a DoT whose ability was
        // never validated) read out of bounds and could segfault on
        // ab.name. Clamp to a valid entry instead of crashing.
        if(id < 0 || id >= ABILITY_COUNT) id = 0;
        return ABILITIES[id];
    }

    bool validability(int id)
    {
        return id >= 0 && id < ABILITY_COUNT;
    }

    // Kept for the rpg module's session state; now the step-5 formula.
    int maxmana(int level)
    {
        return stat_maxmana(level);
    }

    // v0.1.8: class ability lists for the HUD hotbar and keybinds.
    int classabilities(const char *arch, int *out, int max)
    {
        if(!out || max <= 0) return 0;
        int n = 0;
        if(arch && !strcmp(arch, "Warrior"))
        {
            if(n < max) out[n++] = 9;  // Quick Slash (filler, slot 1 / auto-attack, v0.1.146)
            if(n < max) out[n++] = 0;  // Power Strike
            if(n < max) out[n++] = 7;  // Rend (bleed DoT, v0.1.8 fix 15)
            if(n < max) out[n++] = 16; // Shield Smash (Warrior trio, Nov 29)
            if(n < max) out[n++] = 17; // Concussive Blow (dizzy slow, Warrior trio, Nov 29)
            if(n < max) out[n++] = 18; // Sweeping Blow (cone, Warrior trio, Nov 29)
        }
        else if(arch && !strcmp(arch, "Magi"))
        {
            if(n < max) out[n++] = 1;  // Spark Bolt
            if(n < max) out[n++] = 3;  // Arcane Bolt
            if(n < max) out[n++] = 4;  // Ice Bolt
            if(n < max) out[n++] = 10; // Arcane Nova (Magi AoE, Nov 29)
            if(n < max) out[n++] = 11; // Flamestrike (Magi AoE, Nov 29)
            if(n < max) out[n++] = 12; // Blizzard (Magi AoE, Nov 29)
        }
        else if(arch && !strcmp(arch, "Ranger"))
        {
            if(n < max) out[n++] = 8;  // Quick Shot (filler, slot 1 / auto-attack, v0.1.146)
            if(n < max) out[n++] = 5;  // Arrow Shot
            if(n < max) out[n++] = 6;  // Venom Shot (poison DoT, v0.1.8 fix 10)
            if(n < max) out[n++] = 13; // Crippling Shot (rope-net AoE snare, Ranger trio, Nov 29)
            if(n < max) out[n++] = 14; // Volley (single-target, AoE visual, Ranger trio, Nov 29)
            if(n < max) out[n++] = 15; // Heartseeker (finisher, Ranger trio, Nov 29)
        }
        return n;
    }
}
