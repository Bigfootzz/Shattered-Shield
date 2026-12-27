// Environmental damage tuning: drowning + fall damage (WoW-adapted,
// Ed-approved Dec 26 2026, dev-testing). Pure constants + math, no engine
// dependencies, so the server (authoritative), the client HUD (display
// extrapolation only) and the unit test all share one definition.
//
// Scale anchors (measured in this codebase, Dec 26):
//   - Visual humanoid height ~60-65u; physics capsule eyeheight 14u,
//     feet are the N_POS z convention (server state.o.z is feet).
//   - maxspeed 100u/s, gravity 200u/s^2, jump velocity 125u/s
//     (jump apex ~39u above takeoff).
//   - Riverbend terrain relief is 180u total (1104..1284), water
//     level 1144, deep-water threshold 12u submerged; a forced deep
//     crossing takes ~36-39s (Scout measurement, e5802d4).
//
// WoW reference (research summary): breath historically 60s, later
// 3min, blue meter, large health chunks/sec once empty; fall damage
// is a percentage of max health by distance (~40ft safe, then
// ~1.8%/yard, lethal ~207ft), deep water avoids it, shallow water
// over ground can still hurt. Adapted to SS scale/gameplay below:
// WoW's literal safe distance (~430u at 1m=35.8u) would make fall
// damage unreachable on current maps (Riverbend's whole relief is
// 180u), so the safe distance is set by gameplay instead.
#ifndef RPG_ENVDAMAGE_H
#define RPG_ENVDAMAGE_H

namespace rpg
{
namespace env
{
    // --- Breath / drowning ---
    // 30s: enough to escape a bad entry or a short submerged detour,
    // not enough to comfortably cross Riverbend's deep channel
    // submerged (36-39s) - bridges stay the route, and surfacing to
    // breathe in the channel still leaves the slow deep-water slog.
    static const int BREATH_MAX_MS = 30000;
    // Refill at the surface is 3x the drain rate (WoW-style quick
    // recovery once the head is out), so brief surface bobs help but
    // do not instantly reset a nearly-empty meter.
    static const int BREATH_REFILL_MULT = 3;
    // HUD warning threshold: meter turns red and flashes at/below
    // this much breath remaining.
    static const int BREATH_WARN_MS = 10000;
    // Once breath is empty and the head stays under, drowning ticks
    // this percent of max health once per second (10 ticks to die
    // from full, matching WoW's large-chunk feel).
    static const int DROWN_PCT_PER_SEC = 10;
    static const int DROWN_TICK_MS = 1000;

    // Advance breath by dtms. Returns the new breath in ms, clamped
    // to [0, BREATH_MAX_MS]. Submerged drains 1x, surface refills
    // BREATH_REFILL_MULT x.
    static inline int breathstep(int breathms, bool submerged, int dtms)
    {
        if(dtms < 0) dtms = 0;
        int next = submerged ? breathms - dtms
                             : breathms + dtms*BREATH_REFILL_MULT;
        if(next < 0) next = 0;
        if(next > BREATH_MAX_MS) next = BREATH_MAX_MS;
        return next;
    }

    // Drowning damage for one tick: percent of max health, at
    // least 1 so the tick always registers.
    static inline int drowndamage(int maxhealth)
    {
        int dmg = maxhealth*DROWN_PCT_PER_SEC/100;
        return dmg < 1 ? 1 : dmg;
    }

    // --- Fall damage ---
    // Safe fall distance in world units: ~2.6x jump apex, ~1.5
    // visual body heights. Normal ledge drops and jump-downs are
    // free; a full Riverbend relief drop (~140-180u) costs a
    // noticeable but survivable chunk.
    static const float FALL_SAFE_U = 100.0f;
    // Lethal fall distance: at/above this, damage is 100% of max
    // health. Between safe and lethal, damage scales linearly as a
    // percent of max health (WoW-style): 180u=10%, 300u=25%,
    // 500u=50%, 900u=100%.
    static const float FALL_LETHAL_U = 900.0f;
    // Water cushion: landing in water at least this deep (feet this
    // far below the surface when the fall is arrested / ground is
    // reached) takes no fall damage - same 12u as Riverbend's
    // deep-water threshold. Shallower water over ground cushions
    // linearly (6u deep = half damage), so hitting the bottom
    // through shallow water still hurts.
    static const float FALL_WATER_DEEP_U = 12.0f;

    // Percent of max health for a fall of fallu units landing in
    // water waterdepthu deep at the feet (0 = dry land). 0 when
    // safe or deep-water saved; capped at 100.
    static inline float fallpct(float fallu, float waterdepthu)
    {
        if(fallu <= FALL_SAFE_U) return 0.0f;
        if(waterdepthu >= FALL_WATER_DEEP_U) return 0.0f;
        float pct = (fallu - FALL_SAFE_U)/(FALL_LETHAL_U - FALL_SAFE_U)*100.0f;
        if(waterdepthu > 0.0f) pct *= 1.0f - waterdepthu/FALL_WATER_DEEP_U;
        if(pct > 100.0f) pct = 100.0f;
        if(pct < 0.0f) pct = 0.0f;
        return pct;
    }

    // Fall damage points for maxhealth. Any damaging fall costs at
    // least 1 HP (a barely-over-safe fall chips rather than silently
    // rounding to nothing); a lethal fall costs the full bar.
    static inline int falldamage(int maxhealth, float fallu, float waterdepthu)
    {
        float pct = fallpct(fallu, waterdepthu);
        if(pct <= 0.0f || maxhealth <= 0) return 0;
        int dmg = int(maxhealth*pct/100.0f + 0.5f);
        if(dmg < 1) dmg = 1;
        if(dmg > maxhealth) dmg = maxhealth;
        return dmg;
    }
} // namespace env
} // namespace rpg

#endif
