/* requests_test.c - requests_core.h: which kill events are a mirror's copy (requests.c). Plays the game's
 * kill ring (Reward_LogActorEventAndAwardPP), its expiry into the event queue
 * (Quest_TickDailyTimersAndQueueEvents) and the dispatch (NpcAi_AdvanceQuestProgressAndScheduleReaction)
 * on plain arrays, and checks that a remembered kill is skipped once and only once, and that a record
 * whose kill vanished (map entry, queue reset or prune) does not swallow a later real kill. */
#include <stdio.h>
#include <string.h>
#include "requests_core.h"

static int s_fail;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL: %s (line %d)\n", what, __LINE__); s_fail = 1; } } while (0)

static uint8_t ring[REQK_RING_SLOTS * REQK_RING_STRIDE];
static uint8_t queue[REQK_QUEUE_SLOTS * 8];
static ReqSkip skip[REQK_RING_SLOTS];
static int progress;

/* Reward_LogActorEventAndAwardPP: first slot with id 0 */
static int game_log(uint32_t chr, int16_t x, int16_t y)
{
    int k;
    for (k = 0; k < REQK_RING_SLOTS; k++) {
        uint8_t *e = ring + REQK_RING_STRIDE * k;
        uint32_t id, cd = 72;
        memcpy(&id, e, 4);
        if (id) continue;
        memcpy(e, &chr, 4); memcpy(e + 4, &cd, 4); memcpy(e + 8, &x, 2); memcpy(e + 10, &y, 2);
        return k;
    }
    return -1;
}
/* requests.c reward_log_hook */
static void hook_log(uint32_t chr, int16_t x, int16_t y, int mirror)
{
    uint32_t before[REQK_RING_SLOTS];
    int k;
    reqk_prune(skip, REQK_RING_SLOTS, ring, queue);
    if (mirror) for (k = 0; k < REQK_RING_SLOTS; k++) memcpy(&before[k], ring + REQK_RING_STRIDE * k, 4);
    game_log(chr, x, y);
    if (mirror && (k = reqk_new_slot(before, ring)) >= 0) reqk_add(skip, REQK_RING_SLOTS, ring, k);
}
/* Quest_TickDailyTimersAndQueueEvents: count down, expired slots become kind 15 + kind 1 */
static void game_tick(void)
{
    int k;
    for (k = 0; k < REQK_RING_SLOTS; k++) {
        uint8_t *e = ring + REQK_RING_STRIDE * k;
        uint32_t id, cd;
        memcpy(&id, e, 4); memcpy(&cd, e + 4, 4);
        if (!id) continue;
        if (cd) { cd--; memcpy(e + 4, &cd, 4); continue; }
        {
            int q;
            uint16_t kinds[2] = { 15, 1 }, w;
            int j;
            for (j = 0; j < 2; j++) {
                for (q = 0; q < REQK_QUEUE_SLOTS && reqk_u16(queue + 8 * q); q++) {}
                if (q == REQK_QUEUE_SLOTS) continue;
                memcpy(queue + 8 * q, &kinds[j], 2);
                w = (uint16_t)id; memcpy(queue + 8 * q + 2, &w, 2);
                memcpy(queue + 8 * q + 4, e + 10, 2);   /* y */
                memcpy(queue + 8 * q + 6, e + 8, 2);    /* x */
            }
        }
        memset(e, 0, 4);
    }
}
/* NpcAi_TickOneActor: pop the head; kind 15 through requests.c advance_hook */
static void game_pop_all(void)
{
    while (reqk_u16(queue)) {
        if (reqk_u16(queue) == REQK_EV_KILL) {
            int any = 0, i;
            for (i = 0; i < REQK_RING_SLOTS; i++) any |= skip[i].used;
            if (!(any && (reqk_prune(skip, REQK_RING_SLOTS, ring, queue), reqk_consume(skip, REQK_RING_SLOTS, queue))))
                progress++;
        }
        memmove(queue, queue + 8, sizeof queue - 8);
        memset(queue + sizeof queue - 8, 0, 8);
    }
}
static void run_frames(int n) { while (n--) { game_tick(); game_pop_all(); } }
static int records(void) { int i, n = 0; for (i = 0; i < REQK_RING_SLOTS; i++) n += skip[i].used; return n; }
static void reset(void) { memset(ring, 0, sizeof ring); memset(queue, 0, sizeof queue); memset(skip, 0, sizeof skip); progress = 0; }

int main(void)
{
    /* 1. a real kill counts */
    reset();
    hook_log(60, 10, 20, 0);
    run_frames(80);
    CHECK(progress == 1, "own kill counts once");
    CHECK(records() == 0, "no record for an own kill");

    /* 2. a mirror's kill does not count, and its record is consumed */
    reset();
    hook_log(60, 10, 20, 1);
    CHECK(records() == 1, "mirror kill remembered");
    run_frames(80);
    CHECK(progress == 0, "mirror kill not counted");
    CHECK(records() == 0, "record consumed");

    /* 3. mirror and own kill of the same species at once: exactly one counts */
    reset();
    hook_log(60, 10, 20, 1);
    hook_log(60, 30, 40, 0);
    run_frames(80);
    CHECK(progress == 1, "own kill counts beside a mirror kill of the same species");
    CHECK(records() == 0, "record consumed (mixed)");

    /* 4. same species, same tile: one skipped, one counted */
    reset();
    hook_log(60, 10, 20, 1);
    hook_log(60, 10, 20, 0);
    run_frames(80);
    CHECK(progress == 1, "two identical kills: one counted");

    /* 5. the ring cleared by a map entry before expiry: the record goes, a later real kill counts */
    reset();
    hook_log(60, 10, 20, 1);
    run_frames(10);
    memset(ring, 0, sizeof ring);                /* Map_OnEnter_QueueMapEvents */
    hook_log(60, 10, 20, 0);                     /* own kill on the same tile and species */
    run_frames(80);
    CHECK(progress == 1, "stale record does not swallow a later own kill (ring cleared)");

    /* 6. the queue reset after expiry (scene reset): stale record pruned at the next mirror log */
    reset();
    hook_log(60, 10, 20, 1);
    { int f; for (f = 0; f < 73; f++) game_tick(); }   /* expired into the queue; the queue is held (a scene runs) */
    memset(queue, 0, sizeof queue);              /* SceneContext_ResetAndZeroQueue (if not popped yet) */
    hook_log(61, 1, 1, 1);                       /* another mirror kill: prunes the stale one */
    CHECK(records() == 1, "stale record pruned when the next mirror kill is logged");
    hook_log(60, 10, 20, 0);
    run_frames(80);
    CHECK(progress == 1, "own kill after a queue reset counts; the 61 mirror kill does not");

    /* 7. a full ring: the game drops the kill, nothing remembered */
    reset();
    {
        int k;
        for (k = 0; k < REQK_RING_SLOTS; k++) game_log(100 + k, 0, 0);
    }
    hook_log(60, 10, 20, 1);
    CHECK(records() == 0, "full ring: nothing remembered");

    /* 8. many mirror kills in a row */
    reset();
    {
        int k;
        for (k = 0; k < 10; k++) hook_log(60, (int16_t)k, 5, 1);
        hook_log(60, 99, 5, 0);
    }
    run_frames(80);
    CHECK(progress == 1, "ten mirror kills and one own kill: one counted");
    CHECK(records() == 0, "all ten consumed");

    if (s_fail) { printf("requests_test: FAILED\n"); return 1; }
    printf("requests_test: all passed\n");
    return 0;
}
