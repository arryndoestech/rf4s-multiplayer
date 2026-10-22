/* HP scaling with the player count (src/hpscale.h, DESIGN.md section 10 "HP scaling with the player
 * count"): the factor, the scaled max, the base that survives Actor_RecomputeStats, the undo for a
 * tamed monster, the re-base of an adopted mirror and the scale-once rule.
 * Build + run: cmd //c "C:\abs\path\tests\build_tests.bat" */
#include <stdio.h>
#include "hpscale.h"

static int g_fail;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

/* what Actor_RecomputeStats does to a monster's HP: +8 = +0x1A4 + bonuses, +0 kept */
static void recompute(HpsStats *s, int32_t extra) { s->max = s->base + extra; }

int main(void)
{
    HpsStats s;
    int32_t d;

    /* the panel's values */
    CHECK(hps_pct_clamp(-5) == 0 && hps_pct_clamp(0) == 0, "clamped at 0");
    CHECK(hps_pct_clamp(50) == 50 && hps_pct_clamp(54) == 50 && hps_pct_clamp(55) == 60, "steps of 10");
    CHECK(hps_pct_clamp(300) == 300 && hps_pct_clamp(999) == 300, "clamped at 300");

    /* the factor */
    CHECK(hps_mult_q12(50, 1) == 4096, "one player: x1");
    CHECK(hps_mult_q12(50, 0) == 4096, "no session: x1");
    CHECK(hps_mult_q12(50, 2) == 6144, "two players, +50%%: x1.5");
    CHECK(hps_mult_q12(50, 4) == 10240, "four players, +50%%: x2.5");
    CHECK(hps_mult_q12(0, 4) == 4096, "factor 0: x1");
    CHECK(hps_mult_q12(300, 4) == 4096 * 10, "four players, +300%%: x10");
    CHECK(hps_mult_q12(100, 2) == 8192, "two players, +100%%: x2");

    /* the max */
    CHECK(hps_scale_max(1000, 6144) == 1500, "1000 x1.5");
    CHECK(hps_scale_max(1, 6144) == 2, "1 x1.5 rounds to 2");
    CHECK(hps_scale_max(1000, 4096) == 1000, "x1 unchanged");
    CHECK(hps_scale_max(0, 6144) == 0, "no HP: unchanged");
    CHECK(hps_scale_max(900000000, 40960) == HPS_HP_CAP, "capped at the game's clamp");

    /* current HP keeps its share */
    CHECK(hps_prop(1000, 1000, 1500) == 1500, "full stays full");
    CHECK(hps_prop(500, 1000, 1500) == 750, "half stays half");
    CHECK(hps_prop(1, 1000, 1500) == 1, "alive stays alive");
    CHECK(hps_prop(0, 1000, 1500) == 0, "dead stays dead");
    CHECK(hps_prop(1, 1000, 100) == 1, "alive stays alive when shrinking");

    /* scale a fresh monster: max 1000 = base 980 + bonus 20, two players, +50% */
    s.hp = 1000; s.max = 1000; s.base = 980;
    d = hps_apply(&s, hps_mult_q12(50, 2));
    CHECK(d == 500 && s.hp == 1500 && s.max == 1500 && s.base == 1480, "scaled: delta %d, %d/%d base %d", d, s.hp, s.max, s.base);
    /* a hit's Actor_RecomputeStats keeps it */
    s.hp = 1200;
    recompute(&s, 20);
    CHECK(s.max == 1500 && s.hp == 1200, "the recompute gives the scaled max again (%d)", s.max);
    /* x1 changes nothing */
    s.hp = 1000; s.max = 1000; s.base = 1000;
    CHECK(hps_apply(&s, 4096) == 0 && s.max == 1000 && s.base == 1000 && s.hp == 1000, "x1: untouched");

    /* undo (tamed): back to the natural max, the share kept */
    s.hp = 750; s.max = 1500; s.base = 1480;
    hps_unapply(&s, 500);
    CHECK(s.max == 1000 && s.base == 980 && s.hp == 500, "unscaled: %d/%d base %d", s.hp, s.max, s.base);
    recompute(&s, 20);
    CHECK(s.max == 1000, "the recompute gives the natural max");

    /* an adopted mirror: the stream wrote the authority's scaled max 1500 into +8, its own base is the
     * natural 980 (bonus 20 when it was spawned) */
    CHECK(hps_rebase(1500, 20) == 1480, "re-based: %d", hps_rebase(1500, 20));
    CHECK(hps_rebase(10, 20) == 1, "never below 1");

    /* scale once */
    CHECK(hps_should_scale(1, 2, 50, 1000, 1000, 0), "fresh, unhurt, two players");
    CHECK(!hps_should_scale(0, 2, 50, 1000, 1000, 0), "option off");
    CHECK(!hps_should_scale(1, 1, 50, 1000, 1000, 0), "alone in the session");
    CHECK(!hps_should_scale(1, 2, 0, 1000, 1000, 0), "factor 0");
    CHECK(!hps_should_scale(1, 2, 50, 1000, 1000, 1), "already tracked or mirrored on this visit");
    CHECK(!hps_should_scale(1, 2, 50, 999, 1000, 0), "hurt: a fight already began");
    CHECK(!hps_should_scale(1, 2, 50, 0, 0, 0), "no stats");

    if (g_fail) { printf("hpscale_test: %d FAILED\n", g_fail); return 1; }
    printf("hpscale_test: all passed\n");
    return 0;
}
