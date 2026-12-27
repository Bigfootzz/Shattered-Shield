// Unit test for src/rpg/envdamage.h (drowning + fall damage tuning).
// Standalone: g++ -std=c++11 -I src tools/envdamage_test.cpp -o /tmp/envdamage_test
#include <cstdio>
#include <cmath>
#include "rpg/envdamage.h"

static int failures = 0;
#define CHECK(cond) do { if(!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while(0)
#define CHECKF(a, b) CHECK(fabsf((a) - (b)) < 0.01f)

int main()
{
    using namespace rpg::env;

    // Breath: 30s drain, 3x refill, clamps both ends.
    CHECK(BREATH_MAX_MS == 30000);
    CHECK(breathstep(BREATH_MAX_MS, true, 1000) == 29000);
    CHECK(breathstep(1000, true, 5000) == 0);
    CHECK(breathstep(0, false, 1000) == 3000);          // 3x refill
    CHECK(breathstep(29000, false, 1000) == BREATH_MAX_MS);
    CHECK(breathstep(BREATH_MAX_MS, false, 1000) == BREATH_MAX_MS);
    CHECK(breathstep(15000, true, -5) == 15000);        // negative dt ignored
    // Full drain then full refill takes 10s at surface.
    CHECK(breathstep(0, false, 10000) == BREATH_MAX_MS);

    // Drowning: 10% max HP per tick, min 1.
    CHECK(drowndamage(130) == 13);
    CHECK(drowndamage(100) == 10);
    CHECK(drowndamage(5) == 1);

    // Fall: safe at/below 100u (jump apex 39u, ledge drops free).
    CHECKF(fallpct(0, 0), 0);
    CHECKF(fallpct(39, 0), 0);
    CHECKF(fallpct(FALL_SAFE_U, 0), 0);
    // Linear percent of max health past safe, lethal at 900u.
    CHECKF(fallpct(180, 0), 10);     // full Riverbend relief drop
    CHECKF(fallpct(300, 0), 25);
    CHECKF(fallpct(500, 0), 50);
    CHECKF(fallpct(FALL_LETHAL_U, 0), 100);
    CHECKF(fallpct(2000, 0), 100);   // capped
    CHECK(falldamage(130, 180, 0) == 13);
    CHECK(falldamage(130, 900, 0) == 130);
    CHECK(falldamage(130, 101, 0) == 1);  // barely-over chips 1
    CHECK(falldamage(130, 100, 0) == 0);

    // Water: deep (>=12u at feet) saves completely, shallow cushions.
    CHECKF(fallpct(900, FALL_WATER_DEEP_U), 0);
    CHECKF(fallpct(900, 30), 0);
    CHECKF(fallpct(500, 6), 25);     // half depth = half damage
    CHECKF(fallpct(500, 3), 37.5f);
    CHECK(falldamage(130, 500, 12) == 0);
    CHECK(falldamage(130, 500, 6) == 33); // 25% of 130 = 32.5 -> 33

    if(failures) { printf("%d failure(s)\n", failures); return 1; }
    printf("envdamage_test: all checks pass\n");
    return 0;
}
