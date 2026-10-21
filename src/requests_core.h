/* requests_core.h - the pure part of requests.c (no game memory, no Windows): which pending kill
 * events of the game's kill ring are copies of another PC's kill and must not advance a request
 * here. Included by requests.c and tests/requests_test.c.
 *
 * Game layout (RF4S.exe, read in IDA):
 *   kill ring  = g_currentSceneContext (+0xE3CB10) +672, 16 x 12 B, written by
 *                Reward_LogActorEventAndAwardPP (+0x1F1330) into the first slot with id 0:
 *                +0 u32 id (the dead actor's char, actor +8), +4 u32 countdown (72 frames, 0 with
 *                FLG_DEFEAT_TIME_0), +8 i16 x (actor +0x58 >> 12), +10 i16 y (actor +0x5C >> 12).
 *   event queue = g_currentSceneContext +0x1A0 (+0xE3CCB0), 32 x 8 B, u16 kind at +0 (0 = end).
 *                Quest_TickDailyTimersAndQueueEvents (+0x1FA420) turns an expired ring slot into
 *                kind 15 {+2 u16 id, +4 u16 y, +6 u16 x} (then kind 1, same words) and clears it.
 *   kind 15 is dispatched to NpcAi_AdvanceQuestProgressAndScheduleReaction (+0x1F23F0) with a
 *   pointer to the queue head entry. */
#pragma once
#include <stdint.h>
#include <string.h>

#define REQK_RING_SLOTS   16
#define REQK_RING_STRIDE  12
#define REQK_QUEUE_SLOTS  32
#define REQK_EV_KILL      15

typedef struct {
    uint8_t  used;
    uint8_t  slot;      /* the ring slot it was written to */
    uint16_t x, y;      /* ring +8 / +10 */
    uint32_t id;        /* ring +0 (char) */
} ReqSkip;

static uint32_t reqk_ring_id(const uint8_t *ring, int k) { uint32_t v; memcpy(&v, ring + REQK_RING_STRIDE * k, 4); return v; }
static uint16_t reqk_u16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }

/* the ring slot still holds this kill (not fired yet) */
static int reqk_in_ring(const ReqSkip *s, const uint8_t *ring)
{
    const uint8_t *e = ring + REQK_RING_STRIDE * s->slot;
    return reqk_ring_id(ring, s->slot) == s->id && reqk_u16(e + 8) == s->x && reqk_u16(e + 10) == s->y;
}

/* a kind-15 entry of the queue is this kill */
static int reqk_event_is(const ReqSkip *s, const uint8_t *ev)
{
    return reqk_u16(ev) == REQK_EV_KILL && reqk_u16(ev + 2) == (uint16_t)s->id
        && reqk_u16(ev + 4) == s->y && reqk_u16(ev + 6) == s->x;
}
static int reqk_in_queue(const ReqSkip *s, const uint8_t *queue)
{
    int i;
    for (i = 0; i < REQK_QUEUE_SLOTS && reqk_u16(queue + 8 * i); i++)
        if (reqk_event_is(s, queue + 8 * i)) return 1;
    return 0;
}

/* forget records whose kill is neither waiting in the ring nor queued: the ring was cleared
 * (Map_OnEnter_QueueMapEvents memsets it on every map entry), the queue was reset
 * (SceneContext_ResetAndZeroQueue) or pruned (EventQueue_PruneAndInsertPriorityEvent drops kind 15).
 * Returns how many were dropped. */
static int reqk_prune(ReqSkip *list, int n, const uint8_t *ring, const uint8_t *queue)
{
    int i, dropped = 0;
    for (i = 0; i < n; i++)
        if (list[i].used && !reqk_in_ring(&list[i], ring) && !reqk_in_queue(&list[i], queue)) {
            list[i].used = 0;
            dropped++;
        }
    return dropped;
}

/* after Reward_LogActorEventAndAwardPP ran: the slot it filled (id 0 before, non-zero now), or -1 */
static int reqk_new_slot(const uint32_t before[REQK_RING_SLOTS], const uint8_t *ring)
{
    int k;
    for (k = 0; k < REQK_RING_SLOTS; k++)
        if (!before[k] && reqk_ring_id(ring, k)) return k;
    return -1;
}

/* remember ring slot k as a kill that must not be counted here; 0 = no room (cannot happen: one
 * record per ring slot) */
static int reqk_add(ReqSkip *list, int n, const uint8_t *ring, int k)
{
    int i;
    const uint8_t *e = ring + REQK_RING_STRIDE * k;
    for (i = 0; i < n; i++) if (!list[i].used) break;
    if (i == n) return 0;
    list[i].used = 1;
    list[i].slot = (uint8_t)k;
    list[i].id = reqk_ring_id(ring, k);
    list[i].x = reqk_u16(e + 8);
    list[i].y = reqk_u16(e + 10);
    return 1;
}

/* the kind-15 event ev is being dispatched: 1 = it is a remembered kill (record consumed, skip the
 * progress), 0 = count it */
static int reqk_consume(ReqSkip *list, int n, const uint8_t *ev)
{
    int i;
    for (i = 0; i < n; i++)
        if (list[i].used && reqk_event_is(&list[i], ev)) { list[i].used = 0; return 1; }
    return 0;
}
