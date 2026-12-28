// Shattered Shield event bus (Godot list item 5, Dec 11 2026).
// See events.h for the design rules. Static storage only: no heap
// allocation on subscribe, emit, or unsubscribe.
#include "events.h"
#include <cstring>

namespace rpg
{
    namespace events
    {
        namespace
        {
            struct sub
            {
                handler fn;
                void *ctx;
                int id;
            };

            sub subs[EV_COUNT][MAX_SUBS];
            int counts[EV_COUNT];
            int nextid = 1;

            void copyname(char *dst, const char *src)
            {
                if(!src) { dst[0] = '\0'; return; }
                std::strncpy(dst, src, 63);
                dst[63] = '\0';
            }
        }

        int subscribe(int type, handler fn, void *ctx)
        {
            if(type <= EV_NONE || type >= EV_COUNT || !fn) return -1;
            if(counts[type] >= MAX_SUBS) return -1;
            sub &s = subs[type][counts[type]++];
            s.fn = fn;
            s.ctx = ctx;
            s.id = nextid++;
            return s.id;
        }

        bool unsubscribe(int handle)
        {
            if(handle <= 0) return false;
            for(int t = 1; t < EV_COUNT; t++)
                for(int i = 0; i < counts[t]; i++)
                    if(subs[t][i].id == handle)
                    {
                        // Mark dead instead of compacting: an emit in
                        // progress holds indices into this table, and
                        // compaction would shift handlers under it.
                        // Dead slots are reclaimed by clear(); at our
                        // scale (init-time subscribers) that is enough.
                        subs[t][i].fn = 0;
                        subs[t][i].ctx = 0;
                        subs[t][i].id = 0;
                        return true;
                    }
            return false;
        }

        void clear()
        {
            std::memset(subs, 0, sizeof(subs));
            std::memset(counts, 0, sizeof(counts));
        }

        int subscribercount(int type)
        {
            if(type <= EV_NONE || type >= EV_COUNT) return 0;
            int n = 0;
            for(int i = 0; i < counts[type]; i++)
                if(subs[type][i].fn) n++;
            return n;
        }

        int emit(const event &ev)
        {
            if(ev.type <= EV_NONE || ev.type >= EV_COUNT) return 0;
            // Snapshot the count: handlers subscribed during this emit
            // wait for the next one. Handlers unsubscribed during this
            // emit have fn == 0 and are skipped.
            int n = counts[ev.type];
            int ran = 0;
            for(int i = 0; i < n; i++)
            {
                handler fn = subs[ev.type][i].fn;
                void *ctx = subs[ev.type][i].ctx;
                if(fn) { fn(ev, ctx); ran++; }
            }
            return ran;
        }

        int emit(int type, const char *actor, const char *target,
                 int a, int b, float x, float y, float z, const char *text)
        {
            event ev;
            ev.type = type;
            copyname(ev.actor, actor);
            copyname(ev.target, target);
            ev.a = a;
            ev.b = b;
            ev.x = x;
            ev.y = y;
            ev.z = z;
            ev.text = text;
            return emit(ev);
        }
    }
}
