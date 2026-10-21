/* castrules.h test: the host's claim arbitration (first claimant keeps it, handoff to the earliest other,
 * timeout, a player leaving), the local claim life (scene use, holds, grace, cap) and the per-villager
 * precedence. Build + run: cmd //c "C:\abs\path\tests\build_tests.bat" */
#include "castrules.h"
#include <stdio.h>

static int g_fail;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

#define B(c) (1ull << (c))

static void test_host(void)
{
    CastHost h;
    cast_host_init(&h);
    /* first claimant keeps it; a second claim does not take it */
    CHECK(cast_host_set(&h, 1, B(3), 100) == 1, "guest 1 claims Volkanon");
    CHECK(h.owner[3] == 1, "owner %d", h.owner[3]);
    CHECK(cast_host_set(&h, 0, B(3) | B(2), 101) == 1, "host claims 3 and 2: 2 is new");
    CHECK(h.owner[3] == 1 && h.owner[2] == 0, "3 stays with 1 (%d), 2 to the host (%d)", h.owner[3], h.owner[2]);
    /* bit 0 (the player) is never a villager */
    cast_host_set(&h, 2, B(0) | B(5), 102);
    CHECK(h.owner[0] == CAST_NOBODY && h.owner[5] == 2, "bit 0 ignored, 5 -> 2");
    /* the owner lets go: the earliest other claimant gets it */
    cast_host_set(&h, 3, B(3), 103);
    CHECK(cast_host_set(&h, 1, 0, 104) == 1, "1 releases");
    CHECK(h.owner[3] == 0, "3 -> host (claimed at 101, before player 4 at 103): %d", h.owner[3]);
    cast_host_set(&h, 0, B(2), 105);
    CHECK(h.owner[3] == 3, "host lets 3 go -> player 4: %d", h.owner[3]);
    /* the same claim re-sent does not change its age */
    cast_host_set(&h, 3, B(3), 200);
    CHECK(h.since[3][3] == 103, "since kept %u", h.since[3][3]);
    /* ties: lower player index */
    cast_host_init(&h);
    cast_host_set(&h, 2, B(7), 50);
    cast_host_set(&h, 1, B(7), 50);
    CHECK(h.owner[7] == 2, "first seen wins even at the same tick: %d", h.owner[7]);
    cast_host_set(&h, 2, 0, 51);
    CHECK(h.owner[7] == 1, "then player 2: %d", h.owner[7]);
    {   /* recompute on a fresh table: same tick -> lower index */
        CastHost t;
        cast_host_init(&t);
        t.mask[3] = B(9); t.since[3][9] = 10;
        t.mask[1] = B(9); t.since[1][9] = 10;
        cast_host_recompute(&t);
        CHECK(t.owner[9] == 1, "tie -> lower index: %d", t.owner[9]);
    }
    /* timeout: a guest that stops refreshing loses its claims; the host's own never time out here */
    cast_host_init(&h);
    cast_host_set(&h, 0, B(4), 0);
    cast_host_set(&h, 1, B(6), 0);
    CHECK(cast_host_expire(&h, 599, 600) == 0, "not yet");
    CHECK(cast_host_expire(&h, 600, 600) == 1 && h.owner[6] == CAST_NOBODY, "guest timed out");
    CHECK(h.owner[4] == 0, "host kept");
    /* a player leaving: its claims pass on */
    cast_host_set(&h, 1, B(4), 700);
    cast_host_set(&h, 2, B(8), 700);
    CHECK(cast_host_forget(&h, 2) == 1 && h.owner[8] == CAST_NOBODY, "left");
    cast_host_forget(&h, 0);
    CHECK(h.owner[4] == 1, "host's claim gone -> guest 1: %d", h.owner[4]);
    CHECK(cast_host_forget(&h, 7) == 0 && cast_host_set(&h, -1, 1, 0) == 0, "bad index");
}

static void test_local(void)
{
    CastLocal l;
    uint32_t t;
    memset(&l, 0, sizeof l);
    CHECK(cast_local_step(&l, 0, 0, 0, 10, 120, 1000) == 0, "nothing");
    CHECK(cast_local_step(&l, 1, 0, 0, 11, 120, 1000) == 1 && l.since == 11, "scene addresses it");
    for (t = 12; t < 11 + 120; t++) CHECK(cast_local_step(&l, 0, 0, 0, t, 120, 1000) == 1, "grace %u", t);
    CHECK(cast_local_step(&l, 0, 0, 0, 131, 120, 1000) == 0, "released after the grace");
    /* a strong hold (LockNpcPose) keeps it without a scene and starts a claim by itself */
    memset(&l, 0, sizeof l);
    CHECK(cast_local_step(&l, 0, 1, 0, 5, 120, 1000) == 1, "park alone claims");
    CHECK(cast_local_step(&l, 0, 1, 0, 50000, 120, 1000) == 1, "park lasts past the cap");
    CHECK(cast_local_step(&l, 0, 0, 0, 50119, 120, 1000) == 1 && cast_local_step(&l, 0, 0, 0, 50120, 120, 1000) == 0, "park ends -> grace");
    /* a weak hold keeps it up to the cap after the last scene use */
    memset(&l, 0, sizeof l);
    cast_local_step(&l, 1, 0, 0, 100, 120, 1000);
    CHECK(cast_local_step(&l, 0, 0, 1, 900, 120, 1000) == 1, "pin");
    CHECK(cast_local_step(&l, 0, 0, 1, 1099, 120, 1000) == 1, "pin, cap reached at 1100");
    CHECK(cast_local_step(&l, 0, 0, 1, 1219, 120, 1000) == 0, "cap + grace: released although the pin stays");
    /* a weak hold alone (no scene of this PC) never starts a claim */
    memset(&l, 0, sizeof l);
    CHECK(cast_local_step(&l, 0, 0, 1, 7, 120, 1000) == 0, "synced pin of someone else");
}

static void test_mode(void)
{
    /* local claim always wins */
    CHECK(cast_mode(1, 2, 0, 1, 10, 10, 10) == CAST_PASS, "own scene");
    CHECK(cast_mode(0, 0, 0, 0, 10, 10, 10) == CAST_PASS, "host still names me");
    CHECK(cast_mode(0, CAST_NOBODY, 0, 1, 10, 10, 10) == CAST_NONE, "unclaimed");
    CHECK(cast_mode(0, 2, 0, 1, 10, 10, 10) == CAST_FOLLOW, "owner here");
    CHECK(cast_mode(0, 2, 0, 0, 20, 20, 10) == CAST_HIDE, "with the owner on another map");
    CHECK(cast_mode(0, 2, 0, 0, 20, 10, 10) == CAST_NONE, "left behind on this map");
    CHECK(cast_mode(0, 2, 0, 0, 10, 10, 10) == CAST_NONE, "owner's room = mine but its body is not here (loading)");
    CHECK(cast_mode(0, 9, 0, 1, 10, 10, 10) == CAST_NONE, "bad owner");
    CHECK(cast_gate_replan(1, 0) && !cast_gate_replan(1, 1) && !cast_gate_replan(0, 0), "gate re-plan");
}

int main(void)
{
    test_host();
    test_local();
    test_mode();
    if (g_fail) { printf("castrules_test: %d FAILED\n", g_fail); return 1; }
    printf("castrules_test: ok\n");
    return 0;
}
