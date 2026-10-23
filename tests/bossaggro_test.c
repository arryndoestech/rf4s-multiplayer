/* Threat split for bosses (src/bossaggro.h, DESIGN.md section 10 "Threat split for bosses"): the
 * interval, the decay, the weights and the weighted pick.
 * Build + run: cmd //c "C:\abs\path\tests\build_tests.bat" */
#include <stdio.h>
#include <string.h>
#include "bossaggro.h"

static int g_fail;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

/* how often each candidate wins over many rolls */
static void tally(const BaCand *c, int n, int rolls, int *out)
{
    uint32_t s = 12345;
    int i;
    memset(out, 0, sizeof(int) * n);
    for (i = 0; i < rolls; i++) {
        int k = ba_pick(c, n, ba_rand(&s));
        if (k >= 0 && k < n) out[k]++;
    }
}

int main(void)
{
    BaCand c[4];
    int hits[4], i;
    uint32_t s = 1, lo = 0xFFFFFFFFu, hi = 0;

    /* the panel's value */
    CHECK(ba_secs_clamp(0) == BA_SECS_MIN && ba_secs_clamp(99) == BA_SECS_MAX && ba_secs_clamp(10) == 10, "clamp");

    /* the interval: 10 s +- 30 % */
    for (i = 0; i < 10000; i++) {
        uint32_t d = ba_next_delay(10, ba_rand(&s));
        if (d < lo) lo = d;
        if (d > hi) hi = d;
    }
    CHECK(lo >= 420 && hi <= 780, "10 s jitter stays in 7..13 s (%u..%u ticks)", lo, hi);
    CHECK(lo < 450 && hi > 750, "10 s jitter uses the whole range (%u..%u ticks)", lo, hi);
    CHECK(ba_next_delay(1, 0) == (uint32_t)BA_SECS_MIN * 60 * 70 / 100, "the value is clamped before use");

    /* decay: an eighth per second, reaches 0 */
    CHECK(ba_decay(800) == 700, "800 -> 700");
    CHECK(ba_decay(1) == 0 && ba_decay(0) == 0, "small amounts reach 0");
    {
        uint32_t d = 100000;
        for (i = 0; i < 5; i++) d = ba_decay(d);
        CHECK(d > 45000 && d < 55000, "about half after 5 s (%u)", d);
    }

    /* weights */
    memset(c, 0, sizeof c);
    c[0].dist = 0;
    CHECK(ba_weight(&c[0], 0) == BA_BASE, "no damage, standing on the boss: the base");
    c[0].dist = BA_DIST_HALF;
    CHECK(ba_weight(&c[0], 0) == BA_BASE / 2, "half at BA_DIST_HALF");
    c[0].dist = 0xFFFFFFFFu;
    CHECK(ba_weight(&c[0], 0) == BA_BASE * BA_DIST_HALF / (BA_DIST_HALF + BA_DIST_CAP), "distance capped");
    c[0].dist = 0; c[0].dmg = 500;
    CHECK(ba_weight(&c[0], 500) == BA_BASE + BA_DMG_BONUS, "all the damage: base + bonus");
    CHECK(ba_weight(&c[0], 1000) == BA_BASE + BA_DMG_BONUS / 2, "half the damage: base + half the bonus");
    c[0].companion = 1;
    CHECK(ba_weight(&c[0], 500) == (BA_BASE + BA_DMG_BONUS) / 2, "a companion counts half");
    c[0].companion = 0; c[0].current = 1; c[0].dmg = 0;
    CHECK(ba_weight(&c[0], 0) == BA_BASE / 2, "the current target counts half");
    c[0].dist = 0xFFFFFFFFu; c[0].companion = 1;
    CHECK(ba_weight(&c[0], 0) >= 1, "never 0");
    c[0].dmg = 0xFFFFFFFFu; c[0].dist = 0; c[0].companion = 0; c[0].current = 0;
    CHECK(ba_weight(&c[0], 4ull * 0xFFFFFFFFu) == BA_BASE + BA_DMG_BONUS / 4, "large damage does not overflow");

    /* the pick */
    CHECK(ba_pick(c, 0, 5) == -1, "nobody: -1");
    memset(c, 0, sizeof c);
    CHECK(ba_pick(c, 1, 0xFFFFFFFFu) == 0, "one candidate: it");

    /* two equal players, the boss on player 0: it moves to player 1 two times in three */
    c[0].current = 1;
    tally(c, 2, 30000, hits);
    CHECK(hits[1] > 19000 && hits[1] < 21000, "equal players: the other one about 2/3 (%d of 30000)", hits[1]);

    /* player 1 dealt all the recent damage: it draws the boss most of the time */
    memset(c, 0, sizeof c);
    c[0].current = 1; c[1].dmg = 900;
    tally(c, 2, 30000, hits);
    CHECK(hits[1] > 26000, "the damage dealer is picked 8 times in 9 (%d of 30000)", hits[1]);

    /* a far player is picked less than a near one */
    memset(c, 0, sizeof c);
    c[0].dist = 40; c[1].dist = 900;
    tally(c, 2, 30000, hits);
    CHECK(hits[0] > hits[1] * 2, "near %d vs far %d", hits[0], hits[1]);

    /* a far player that dealt the damage still has a fair chance */
    memset(c, 0, sizeof c);
    c[0].dist = 40; c[0].current = 1; c[1].dist = 600; c[1].dmg = 1000;
    tally(c, 2, 30000, hits);
    CHECK(hits[1] > 15000, "the far damage dealer %d of 30000", hits[1]);

    /* four candidates: every one is reachable */
    memset(c, 0, sizeof c);
    c[0].current = 1; c[2].companion = 1; c[3].dist = 2000;
    tally(c, 4, 40000, hits);
    for (i = 0; i < 4; i++) CHECK(hits[i] > 0, "candidate %d picked (%d)", i, hits[i]);
    CHECK(hits[1] > hits[0] && hits[1] > hits[2] && hits[1] > hits[3], "the plain near player leads");

    /* the random numbers */
    s = 0;
    CHECK(ba_rand(&s) != 0 && s != 0, "a zero seed still runs");

    if (g_fail) { printf("bossaggro_test: %d FAILED\n", g_fail); return 1; }
    printf("bossaggro_test: all passed\n");
    return 0;
}
