// Shattered Shield event bus (Godot list item 5, Dec 11 2026).
//
// Godot's signal pattern adapted to our scale: systems emit a typed
// event, any number of subscribers react, sender and receiver never
// reference each other. Replaces direct cross-calls and string-prefix
// routing (the "rpg: " conoutf tap chat still uses; chat Phase B is
// planned to emit EV_CHAT_MESSAGE instead).
//
// Design rules, deliberately small:
// - Fixed event enum. Adding an event is one enum line, never a string.
// - Plain payload struct, copied by value onto the stack. No heap
//   allocation per emit, no variants, no stringly-typed fields.
// - Static subscriber table (MAX_SUBS per event). Subscribe at init,
//   unsubscribe by handle, or clear() everything on map change /
//   disconnect so no callback can dangle into freed game state.
// - Deterministic: handlers run in registration order, on the
//   emitting thread, before emit() returns. A handler added during
//   an emit is not called for that emit; a handler removed during an
//   emit is skipped if it has not run yet. Nested emits are allowed.
// - emit() returns how many handlers ran, so a call site can keep a
//   direct fallback until its subscribers are guaranteed registered.
#pragma once

namespace rpg
{
    namespace events
    {
        enum type
        {
            EV_NONE = 0,
            EV_LEVEL_UP,        // actor = character, a = new level
            EV_QUEST_COMPLETED, // actor = character, a = quest id, b = xp granted
            EV_QUEST_ACCEPTED,  // actor = character, target = quest name,
                                // a = quest id, b = stage entered
            EV_QUEST_OBJECTIVE_UPDATED, // actor = character, target = quest
                                // name, a = quest id, b = objective have,
                                // x = objective need (stage advances emit
                                // with the new stage's have/need)
            EV_MONSTER_KILLED,  // actor = killer, target = monster name, a = monster clientnum
            EV_PLAYER_DIED,     // actor = victim, target = killer (may be "")
            EV_PLAYER_RESPAWNED,// actor = character
            EV_FRIEND_ONLINE,   // actor = character who came online
            EV_FRIEND_OFFLINE,  // actor = character who went offline
            EV_AOE_LAND,        // actor = caster, a = ability id, x/y/z = land point
            EV_ITEM_RECEIVED,   // actor = character, target = item name, a = count
            EV_CHAT_MESSAGE,    // reserved for chat Phase B: actor = sender,
                                // target = channel/target name, a = chat type,
                                // text = message (non-owning, valid only
                                // during the emit)
            EV_TRIGGER_ENTER,   // actor = character, target = trigger name, a = id, xyz = pos
            EV_TRIGGER_EXIT,    // same payload as ENTER
            EV_COUNT
        };

        struct event
        {
            int type;
            char actor[64];
            char target[64];
            int a, b;
            float x, y, z;
            const char *text; // non-owning; only valid during emit
        };

        typedef void (*handler)(const event &ev, void *ctx);

        const int MAX_SUBS = 16; // per event type

        // Returns a handle > 0, or -1 when the table for that event is
        // full or the arguments are invalid.
        int subscribe(int type, handler fn, void *ctx = 0);
        bool unsubscribe(int handle);
        // Drop every subscription. Call on map change / disconnect /
        // shutdown; init-time subscribers re-register afterwards.
        void clear();
        int subscribercount(int type);

        // Build and dispatch an event. actor/target may be NULL.
        // Returns the number of handlers that ran.
        int emit(int type, const char *actor = 0, const char *target = 0,
                 int a = 0, int b = 0,
                 float x = 0, float y = 0, float z = 0,
                 const char *text = 0);
        // Dispatch a pre-built event (chat Phase B fills text itself).
        int emit(const event &ev);
    }
}
