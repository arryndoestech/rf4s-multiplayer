/* Standalone test of the dizzy-stars bookkeeping (src/stunfx_logic.h; build: tests\build_tests.bat). */
#include <stdio.h>
#include <string.h>
#include "../src/stunfx_logic.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

int main(void)
{
    static DzTable t;
    int body = 0, comp = 0, other = 0, star1 = 0, star2 = 0, star3 = 0, star4 = 0, i, n;
    uint8_t gen = 0, gen2 = 0;
    uint32_t tick = 100;

    memset(&t, 0, sizeof t);

    /* not dizzy: nothing to spawn, no chick kept */
    CHECK(dz_set(&t, &body, 0, 1, tick, &gen) == 0);
    CHECK(!dz_keep(&t, &star1, &body, tick));
    CHECK(dz_set(&t, NULL, 1, 1, tick, &gen) == 0);

    /* the flag comes on: spawn with the sound, once */
    tick++;
    CHECK(dz_set(&t, &body, 1, 1, tick, &gen) == (DZ_SPAWN | DZ_SOUND));
    CHECK(dz_add_star(&t, &star1, &body, gen));
    CHECK(dz_add_star(&t, &star2, &body, gen));
    CHECK(dz_keep(&t, &star1, &body, tick));
    CHECK(dz_keep(&t, &star2, &body, tick));
    tick++;
    CHECK(dz_set(&t, &body, 1, 1, tick, &gen2) == 0);
    CHECK(gen2 == gen);
    CHECK(dz_keep(&t, &star1, &body, tick));
    /* a chick read with another parent than its own (should not happen) fades */
    CHECK(!dz_keep(&t, &star1, &comp, tick));
    /* an unknown chick fades */
    CHECK(!dz_keep(&t, &star3, &body, tick));

    /* the refresh stops (the module no longer shows it): kept for DZ_FRESH ticks, then faded */
    CHECK(dz_keep(&t, &star1, &body, tick + DZ_FRESH));
    CHECK(!dz_keep(&t, &star1, &body, tick + DZ_FRESH + 1));

    /* hidden (a scene here, the sender hidden): fade; shown again while still dizzy: new chicks, no sound */
    tick++;
    CHECK(dz_set(&t, &body, 1, 0, tick, &gen) == 0);
    CHECK(!dz_keep(&t, &star1, &body, tick));
    tick++;
    CHECK(dz_set(&t, &body, 1, 1, tick, &gen2) == DZ_SPAWN);
    CHECK(gen2 == (uint8_t)(gen + 1));                    /* a new spell number for the new chicks */
    CHECK(!dz_keep(&t, &star1, &body, tick));             /* the old chicks belong to the old spell: they finish fading */
    CHECK(dz_add_star(&t, &star3, &body, gen2));
    CHECK(dz_keep(&t, &star3, &body, tick));

    /* the spell ends: every chick fades */
    tick++;
    CHECK(dz_set(&t, &body, 0, 1, tick, &gen) == 0);
    CHECK(!dz_keep(&t, &star3, &body, tick));
    dz_drop_star(&t, &star3);
    CHECK(dz_star(&t, &star3) == NULL);

    /* a stale entry starts over: the next spell has its sound again */
    tick += 50;
    CHECK(dz_set(&t, &body, 1, 1, tick, &gen) == (DZ_SPAWN | DZ_SOUND));
    /* flag on while hidden first (joined mid-spell during a scene): no spawn; then shown: spawn, no sound */
    CHECK(dz_set(&t, &comp, 1, 0, tick, &gen) == 0);
    tick++;
    CHECK(dz_set(&t, &comp, 1, 1, tick, &gen) == DZ_SPAWN);
    CHECK(dz_add_star(&t, &star4, &comp, gen));
    CHECK(dz_keep(&t, &star4, &comp, tick));

    /* the actor's destroy drops it and its chicks */
    dz_forget(&t, &comp);
    CHECK(dz_find(&t, &comp) == NULL);
    CHECK(dz_star(&t, &star4) == NULL);
    CHECK(!dz_keep(&t, &star4, &comp, tick));
    /* the body's entry is untouched */
    CHECK(dz_find(&t, &body) != NULL);

    /* a reused chick work buffer takes over its old entry */
    CHECK(dz_add_star(&t, &star1, &body, 7));
    CHECK(dz_add_star(&t, &star1, &other, 8));
    for (i = 0, n = 0; i < DZ_STARS; i++) if (t.s[i].task == &star1) n++;
    CHECK(n == 1);
    CHECK(dz_star(&t, &star1)->actor == &other);

    /* full tables: chicks beyond DZ_STARS are refused; actors beyond DZ_ACTORS take the stalest entry */
    {
        static int tasks[DZ_STARS + 1], actors[DZ_ACTORS + 1];
        memset(&t, 0, sizeof t);
        for (i = 0; i < DZ_STARS; i++) CHECK(dz_add_star(&t, &tasks[i], &body, 1));
        CHECK(!dz_add_star(&t, &tasks[DZ_STARS], &body, 1));
        for (i = 0; i < DZ_ACTORS; i++) dz_set(&t, &actors[i], 0, 1, 1000 + (uint32_t)i, &gen);
        CHECK(dz_set(&t, &actors[DZ_ACTORS], 1, 1, 2000, &gen) == (DZ_SPAWN | DZ_SOUND));
        CHECK(dz_find(&t, &actors[0]) == NULL);   /* the stalest one went */
        CHECK(dz_find(&t, &actors[1]) != NULL);
    }

    if (fails) { printf("stunfx_test: %d FAILED\n", fails); return 1; }
    printf("stunfx_test: ok\n");
    return 0;
}
