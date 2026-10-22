/* clock_logic.h test (DESIGN.md section 3, Clock, "Menus and pauses"): the shared game time runs while
 * any player's own clock runs and stops only when every player is in a menu or a scene.
 * Each simulated PC runs the game's time task (seconds += 1.0 per frame while not paused, the minute
 * rolls at 60.0) and every 6 frames (sync_every) takes a later clock from the others through
 * clk_merge_same_day, as mp.c's clock_write_hook does under the region's later-time rule.
 * Build + run: cmd //c "C:\abs\path\tests\build_tests.bat" */
#include <stdio.h>
#include <string.h>
#include "clock_logic.h"

static int g_fail;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

#define NPC 4
typedef struct { uint32_t w[6]; int paused, rolls, inWorld; } Pc;

static Pc g_pc[NPC];
static int g_n;

/* the time task's tick (Calendar_FastForwardForSleep +0x19BCF0 + Calendar_NormalizeTimeCarry +0x19BF60),
 * hours only: no simulated run crosses a day */
static void game_tick(Pc *p)
{
    if (p->paused) return;
    p->w[0] += CLK_SEC_ONE;
    if (p->w[0] >= CLK_SEC_ROLL) {
        p->w[0] -= CLK_SEC_ROLL;
        if (++p->w[1] >= 60) { p->w[1] = 0; p->w[2]++; p->rolls++; }
    }
}

/* one delta round: every PC in the world sends its minute..year; a later one is written at the receiver */
static void exchange(void)
{
    uint32_t sent[NPC][5];
    int a, b;
    for (a = 0; a < g_n; a++) memcpy(sent[a], g_pc[a].w + 1, sizeof sent[a]);
    for (a = 0; a < g_n; a++) {
        if (!g_pc[a].inWorld) continue;
        for (b = 0; b < g_n; b++) {
            if (b == a || !g_pc[b].inWorld) continue;
            if (clk_later(sent[b], g_pc[a].w + 1)) clk_merge_same_day(g_pc[a].w, sent[b]);
        }
    }
}

static uint32_t g_frame;
static void run(int frames)
{
    int i, k;
    for (k = 0; k < frames; k++) {
        for (i = 0; i < g_n; i++) if (g_pc[i].inWorld) game_tick(&g_pc[i]);
        if (++g_frame % 6 == 0) exchange();
    }
}

static int minutes(const Pc *p) { return (int)(p->w[2] * 60 + p->w[1]); }

static void setup(int n, uint32_t hour)
{
    int i;
    memset(g_pc, 0, sizeof g_pc);
    g_n = n;
    g_frame = 0;
    for (i = 0; i < n; i++) {
        g_pc[i].w[1] = 0; g_pc[i].w[2] = hour; g_pc[i].w[3] = 5; g_pc[i].w[4] = 1; g_pc[i].w[5] = 1;
        g_pc[i].inWorld = 1;
    }
}

/* the shared time = the latest clock of the PCs in the world */
static int shared(void)
{
    int i, m = -1;
    for (i = 0; i < g_n; i++) if (g_pc[i].inWorld && minutes(&g_pc[i]) > m) m = minutes(&g_pc[i]);
    return m;
}

int main(void)
{
    int i, t0, n;

    /* 1. the pure rule */
    {
        uint32_t w[6] = { 1234, 10, 8, 5, 1, 1 }, want[5] = { 20, 8, 5, 1, 1 };
        CHECK(clk_merge_same_day(w, want) == 1 && w[1] == 20 && w[2] == 8 && w[0] == 0, "same hour: %u:%u s %u", w[2], w[1], w[0]);
        want[0] = 3; want[1] = 9;
        CHECK(clk_merge_same_day(w, want) == 1 && w[1] == 59 && w[2] == 8 && w[0] == CLK_SEC_ROLL - 1,
              "later hour: %u:%u s %u", w[2], w[1], w[0]);
        want[2] = 6;
        CHECK(clk_merge_same_day(w, want) == 0 && w[3] == 5 && w[1] == 59, "another day changed the clock");
        {
            uint32_t a[5] = { 0, 9, 5, 1, 1 }, b[5] = { 59, 8, 5, 1, 1 }, c[5] = { 0, 0, 1, 2, 1 };
            CHECK(clk_later(a, b) && !clk_later(b, a) && !clk_later(a, a) && clk_later(c, a), "clk_later order");
        }
    }

    /* 2. two players playing: one game minute per 60 frames, not double speed */
    for (n = 2; n <= NPC; n++) {
        setup(n, 8);
        run(3600);
        for (i = 0; i < n; i++)
            CHECK(minutes(&g_pc[i]) >= 8 * 60 + 59 && minutes(&g_pc[i]) <= 9 * 60 + 1, "%d PCs, PC %d at %d min", n, i, minutes(&g_pc[i]));
    }

    /* 3. one player in a menu, the other playing: the time runs on at full speed, and the paused PC
     *    follows the minutes within the same hour */
    setup(2, 8);
    run(600);
    t0 = shared();
    g_pc[1].paused = 1;
    run(1200);
    CHECK(shared() - t0 >= 19 && shared() - t0 <= 21, "one paused: %d minutes in 1200 frames", shared() - t0);
    CHECK(minutes(&g_pc[1]) >= minutes(&g_pc[0]) - 1, "the paused PC lags: %d vs %d", minutes(&g_pc[1]), minutes(&g_pc[0]));

    /* 4. everyone in a menu: the time stands */
    g_pc[0].paused = 1;
    t0 = shared();
    run(3000);
    CHECK(shared() == t0, "all paused: the time moved %d minutes", shared() - t0);

    /* 5. the host (PC 0) pauses across hours while the guest plays: the guest's time runs, the host
     *    waits at :59 of its hour; when its menu closes it rolls each hour once (every hour's callbacks)
     *    and catches up within a few deltas */
    setup(2, 8);
    g_pc[0].paused = 1;
    run(3 * 3600);
    CHECK(minutes(&g_pc[1]) >= 11 * 60 - 1, "guest at %d min after 3 hours", minutes(&g_pc[1]));
    CHECK(g_pc[0].w[2] == 8 && g_pc[0].w[1] == 59 && g_pc[0].rolls == 0, "paused host at %u:%02u, %d rolls", g_pc[0].w[2], g_pc[0].w[1], g_pc[0].rolls);
    g_pc[0].paused = 0;
    run(60);
    CHECK(minutes(&g_pc[0]) >= minutes(&g_pc[1]) - 1, "host caught up: %d vs %d", minutes(&g_pc[0]), minutes(&g_pc[1]));
    CHECK(g_pc[0].rolls == (int)g_pc[0].w[2] - 8, "host rolled %d hours to reach %u", g_pc[0].rolls, g_pc[0].w[2]);
    CHECK(g_pc[1].rolls == (int)g_pc[1].w[2] - 8, "guest rolled %d hours to reach %u", g_pc[1].rolls, g_pc[1].w[2]);

    /* 6. three players, two paused: the third keeps the time running for all */
    setup(3, 8);
    g_pc[0].paused = g_pc[1].paused = 1;
    t0 = shared();
    run(1800);
    CHECK(shared() - t0 >= 29 && shared() - t0 <= 31, "two of three paused: %d minutes", shared() - t0);
    CHECK(minutes(&g_pc[0]) >= minutes(&g_pc[2]) - 1 && minutes(&g_pc[1]) >= minutes(&g_pc[2]) - 1, "paused PCs follow");

    /* 7. a player at the title or loading (not in the world) neither runs nor holds the time; one that
     *    left takes no part either: the time runs with the one player who plays and stops when that
     *    one pauses */
    setup(3, 8);
    g_pc[1].inWorld = 0;
    g_pc[2].inWorld = 0;
    t0 = shared();
    run(1200);
    CHECK(shared() - t0 >= 19 && shared() - t0 <= 21, "alone in the world: %d minutes", shared() - t0);
    g_pc[0].paused = 1;
    t0 = shared();
    run(1200);
    CHECK(shared() == t0, "the only player in the world paused: the time moved");

    /* 8. a pause shorter than a minute changes nothing for the others */
    setup(2, 8);
    run(300);
    g_pc[1].paused = 1;
    run(30);
    g_pc[1].paused = 0;
    run(3300);
    CHECK(minutes(&g_pc[0]) >= 8 * 60 + 59 && minutes(&g_pc[0]) <= 9 * 60 + 1, "short pause: %d", minutes(&g_pc[0]));

    if (g_fail) { printf("clock_test: %d FAILED\n", g_fail); return 1; }
    printf("clock_test: all passed\n");
    return 0;
}
