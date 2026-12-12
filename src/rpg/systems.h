// Godot items 20/21/22/26 (Dec 11 2026): fixed-step RPG systems tick,
// deferred deletion, named groups, trigger volumes.
// Audit note (item 20): movement physics already steps fixed 5ms
// (PHYSFRAMETIME accumulator in physics.cpp); gameplay logic in
// updateworld/serverupdate is variable-rate but timer-based on
// lastmillis/totalmillis. Splitting updateworld itself would break
// per-frame network pump (gets2c/c2sinfo) and input, so the safe
// slice is a fixed 20Hz accumulator for RPG systems that want
// determinism: trigger checks, deferred-deletion sweep, group upkeep.
#pragma once

namespace rpg
{
    namespace systems
    {
        const int FIXED_STEP_MS = 50;      // 20 Hz
        const int MAX_CATCHUP_STEPS = 4;   // cap spiral of death

        struct occupant { int id; const char *name; float x, y, z; };

        // Advance accumulator to now; runs trigger checks + deferred
        // sweep once per fixed step. Returns steps run (0..MAX).
        int tick(int now, const occupant *occ, int nocc);
        int stepcount();                   // total fixed steps run
        void reset();                      // map change / shutdown

        // --- deferred deletion (item 21, queue_free pattern) ---
        typedef void (*deleter)(void *ptr);
        bool queue_free(void *ptr, deleter fn); // false: null/full/dup
        int pending_frees();
        int sweep_frees();                 // run all queued deleters

        // --- groups (item 22): named id sets, ids are clientnums ---
        bool group_add(const char *group, int id);
        bool group_remove(const char *group, int id);
        void group_clear_id(int id);       // despawn: leave all groups
        bool group_has(const char *group, int id);
        int group_count(const char *group);
        int group_get(const char *group, int *out, int maxout);

        // --- trigger volumes (item 26): server-authoritative boxes ---
        // Enter/exit emit EV_TRIGGER_ENTER/EXIT (actor=name,
        // target=trigger name, a=id, xyz=position).
        bool trigger_add(const char *name, float minx, float miny, float minz,
                         float maxx, float maxy, float maxz);
        bool trigger_remove(const char *name);
        int trigger_count();
        int trigger_occupants(const char *name);
    }
}
