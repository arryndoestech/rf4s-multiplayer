/* requests.c - kill-count requests advance once per kill in a shared world (DESIGN.md section 5,
 * "Shops, requests and orders").
 *
 * A villager or board request "Kill: X x N" keeps its progress in its 24-byte template of
 * g_npcQuestRewardTemplates (+0xE9AC54, 24 x 24 B: +0 state 1 accepted / 2 done, +2 target char,
 * +4 count, +12 u16 progress), inside the shared region "requests". The kill reaches it in three steps,
 * all on the PC that runs the defeat:
 *   1. Actor_OnDefeatedCleanup (+0xA8E00) calls Reward_LogActorEventAndAwardPP (+0x1F1330) at
 *      +0xA8F5A: Prince Points for the kill, and the kill goes into the 16-slot ring at
 *      g_currentSceneContext +672 with a 72-frame countdown.
 *   2. Quest_TickDailyTimersAndQueueEvents (+0x1FA420, every NpcAi_PerFrameTick) turns an expired slot
 *      into game event 15 (and event 1, the map's type-17 "monster defeated" scene).
 *   3. Event 15 = slot 15 of g_npcAiEventKindDispatchTable_34 (+0x4DB680, slot at +0x4DB6F8):
 *      NpcAi_AdvanceQuestProgressAndScheduleReaction (+0x1F23F0) adds 1 to the first accepted template
 *      with that target while progress < count (state 2 at count) and plays the type-37 milestone line.
 * With shared monsters every PC on the place runs step 1 for a shared kill: the authority for its real
 * monster, every mirror PC for its mirror (monsters.c mir_kill / boss_defeat). Each PC then added 1 to
 * the same shared counter, and whether the two writes merged into one or two depended on which reached
 * the other first (the host's delta before or after the guest's own event).
 *
 * Here: a kill logged for one of this PC's mirrors (monsters_is_mirror_actor) is remembered (ring slot,
 * char, x, y), and when its event 15 comes up the progress step is skipped; the authority's PC counts
 * the kill and the counter reaches everyone through the region. Event 1, the Prince Points and the
 * rest of the cleanup are untouched. Kills of monsters only this PC has (not shared) count as before.
 * Without a session nothing is remembered and every event passes through. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <string.h>
#include "rf4s.h"
#include "patch.h"
#include "requests_core.h"

int monsters_is_mirror_actor(const void *actor);   /* monsters.c */

#define RVA_Reward_LogActorEventAndAwardPP  0x1F1330   /* (actor): PP for the kill, kill ring entry */
#define SITE_CleanupRewardLog               0xA8F5A    /* E8 in Actor_OnDefeatedCleanup (+0xA8E00), rcx = the dead actor */
#define RVA_NpcAi_AdvanceQuestProgress      0x1F23F0   /* NpcAi_AdvanceQuestProgressAndScheduleReaction (ctx, event) */
#define RVA_EventKindTable_Slot15           0x4DB6F8   /* &g_npcAiEventKindDispatchTable_34[15] (table +0x4DB680) */
#define RVA_g_currentSceneContext           0xE3CB10
#define CTX_KILL_RING                       672        /* 16 x 12 B (Reward_LogActorEventAndAwardPP) */
#define CTX_EVENT_QUEUE                     0x1A0      /* g_gameEventQueue +0xE3CCB0, 32 x 8 B */
#define MAX_SKIP                            REQK_RING_SLOTS

typedef int64_t (__fastcall *RewardLogFn)(void *actor);
typedef char (__fastcall *AdvanceFn)(void *ctx, void *ev);

static ReqSkip  s_skip[MAX_SKIP];
static uint32_t s_skipped, s_counted;
static int      s_installed;

static uint8_t *ring(void)  { return (uint8_t *)RF4(RVA_g_currentSceneContext) + CTX_KILL_RING; }
static uint8_t *queue(void) { return (uint8_t *)RF4(RVA_g_currentSceneContext) + CTX_EVENT_QUEUE; }

/* E8 at +0xA8F5A: the game's call, then remember the ring slot it filled when the dead actor is a mirror */
static int64_t __fastcall reward_log_hook(void *actor)
{
    uint32_t before[REQK_RING_SLOTS];
    int64_t r;
    int k, mirror = actor && mp_session_running() && monsters_is_mirror_actor(actor);
    /* every kill first drops records whose kill vanished (a map entry cleared the ring): this kill may
     * take the same ring slot with the same char and tile, and must not be mistaken for the old one */
    reqk_prune(s_skip, MAX_SKIP, ring(), queue());
    if (mirror) for (k = 0; k < REQK_RING_SLOTS; k++) memcpy(&before[k], ring() + REQK_RING_STRIDE * k, 4);
    r = ((RewardLogFn)RF4(RVA_Reward_LogActorEventAndAwardPP))(actor);
    if (mirror && (k = reqk_new_slot(before, ring())) >= 0) reqk_add(s_skip, MAX_SKIP, ring(), k);
    return r;
}

/* slot 15: skip the progress step for a remembered mirror kill */
static char __fastcall advance_hook(void *ctx, void *ev)
{
    if (ev) {
        int any = 0, i;
        for (i = 0; i < MAX_SKIP; i++) any |= s_skip[i].used;
        if (any) {
            reqk_prune(s_skip, MAX_SKIP, ring(), queue());
            if (reqk_consume(s_skip, MAX_SKIP, (const uint8_t *)ev)) {
                s_skipped++;
                mp_log("requests: kill event of char %u not counted here (a mirror's copy; %u skipped, %u counted)",
                       *(uint16_t *)((uint8_t *)ev + 2), s_skipped, s_counted);
                return 1;   /* the handler's own "handled" (it always returns 1) */
            }
        }
        s_counted++;
    }
    return ((AdvanceFn)RF4(RVA_NpcAi_AdvanceQuestProgress))(ctx, ev);
}

/* Once at load (mp.c). 0 = not installed (unexpected code or data): kill counts then behave as before. */
int requests_install(void)
{
    static const uint8_t kRewardLog[9] = { 0x40, 0x56, 0x48, 0x83, 0xEC, 0x30, 0x8B, 0x71, 0x08 };
    static const uint8_t kAdvance[12]  = { 0x40, 0x55, 0x53, 0x41, 0x55, 0x48, 0x8B, 0xEC, 0x48, 0x83, 0xEC, 0x70 };
    uint64_t want, mine;
    if (s_installed) return 1;
    if (memcmp(RF4(RVA_Reward_LogActorEventAndAwardPP), kRewardLog, sizeof kRewardLog)
        || memcmp(RF4(RVA_NpcAi_AdvanceQuestProgress), kAdvance, sizeof kAdvance)) {
        mp_log("requests: unexpected code bytes; kill-count requests are not deduplicated");
        return 0;
    }
    want = (uint64_t)RF4(RVA_NpcAi_AdvanceQuestProgress);
    mine = (uint64_t)(void *)advance_hook;
    if (RF4V(uint64_t, RVA_EventKindTable_Slot15) != want) {
        mp_log("requests: event slot 15 is not NpcAi_AdvanceQuestProgressAndScheduleReaction; not hooked");
        return 0;
    }
    /* the slot first: wrapped alone it only passes through (nothing is remembered without the call hook) */
    if (!patch_bytes(RVA_EventKindTable_Slot15, (const uint8_t *)&want, (const uint8_t *)&mine, 8, "game event 15 (request kill progress)"))
        return 0;
    if (!hook_call(SITE_CleanupRewardLog, RVA_Reward_LogActorEventAndAwardPP, (void *)reward_log_hook)) {
        mp_log("requests: Actor_OnDefeatedCleanup call not hooked: mirror kills still count");
        return 0;
    }
    s_installed = 1;
    mp_log("requests: kill-count requests advance on the monster authority only");
    return 1;
}
