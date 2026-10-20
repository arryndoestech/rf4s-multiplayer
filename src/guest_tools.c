/* guest_tools.c: the guest body uses ITS OWN tool when it breaks, chops, tills, waters, harvests or fishes.
 *
 * Tool hits. TileObject_ApplyToolHit(tile, actor, kind, ...) (+0x18A7D0) gets the acting actor as its 2nd
 * argument and already uses it for skills (actor+0x138), seeds and watering-can charges (actor's
 * ActorInner +1656 / +1855). Only the tool TIER is read from the host: 8 calls to
 * Player_GetActorInnerOrNull (+0x166180, = g_playerActor[0]->inner) read equip slot 1 (+1656 -> +72)
 * for the hoe (cat 27), axe (31), hammer (30) and sickle (29) cases. The three player callers of
 * ApplyToolHit are wrapped to remember the actor; the 8 inner reads return the guest's ActorInner while
 * the guest is the one hitting.
 *
 * Fishing. Player_TickFishingActive_StateMachine_LureBiteCatchEscape(actor) (+0x174720) is a tick
 * callback installed by one `lea rcx` (+0x1746AB); it is redirected through a wrapper that remembers the
 * actor. While the guest is fishing:
 *   - Fishing_FinalizeCatch's rod tier (call +0x181BB6 -> Fishing_GetEquippedRodWithinCategoryIndex)
 *     comes from the guest's equip slot 1;
 *   - the rod weight table (fishing manager work +468..+543, built by Fishing_RecomputeRodWeights from
 *     g_playerActor[0]) is rebuilt for the guest's rod just before Fishing_PickSpeciesAndSize (call
 *     +0x181BCB) and the host's table is restored byte for byte after it;
 *   - the level-roll count (call +0x181D13 -> Player_GetActor, stats+132) is the guest's;
 *   - the bait-catch action (call +0x1748D3 -> Action_TriggerAttacker(g_playerActor[0]->task, 0x29, ..))
 *     goes to the guest's task.
 *
 * Everything keys off actor pointers inside the lockstep tick, so both PCs decide identically. */
#include <windows.h>
#include <string.h>
#include "patch.h"
#include "rf4s.h"
#include "guest_tools.h"

/* ---- RF4S.exe RVAs (read from the IDB) ---- */
#define RVA_Player_GetActorInnerOrNull       0x166180  /* () -> g_playerActor[0]->inner, NULL while flags & 0x401000 */
#define RVA_Player_GetActor                  0x1661B0  /* () -> g_playerActor[0], same gate */
#define RVA_TileObject_ApplyToolHit          0x18A7D0  /* (tile, actor, kind, a4, a5, a6, a7) */
#define RVA_Item_GetWithinCategoryIndex      0x43C40   /* Item_GetWithinCategoryIndex_Cats27to32(item record) */
#define RVA_Fishing_RecomputeRodWeights      0x180F70  /* () rebuilds fishing manager work +468..+543 */
#define RVA_Fishing_GetEquippedRodIndex      0x184260  /* Fishing_GetEquippedRodWithinCategoryIndex() */
#define RVA_Fishing_PickSpeciesAndSize       0x183A40  /* (out, zone, weight buffer) */
#define RVA_Action_TriggerAttacker           0xB55B0   /* (task, action id, data) */
#define RVA_FishingSM                        0x174720  /* Player_TickFishingActive_StateMachine_LureBiteCatchEscape(actor) */
#define RVA_FishingSM_Lea                    0x1746AB  /* 48 8D 0D rel32 in Player_TickFishingCast_WaitRecoveryThenSpawnLure */
#define RVA_g_fishingMngTask                 0xE95D28  /* Task_t* (work at +0xB0) */

/* ApplyToolHit's player callers (actor in rdx) */
static const uint32_t k_hitCallers[] = {
    0x16C89A,   /* Player_DispatchToolOrAttack (single target) */
    0x16CC1F,   /* Player_TickChargedToolAreaTask (tile entity) */
    0x16CC60,   /* Player_TickChargedToolAreaTask (second list) */
};
/* Player_GetActorInnerOrNull inside ApplyToolHit: pairs per case = category test, tier read */
static const uint32_t k_innerSites[] = {
    0x18AD4A, 0x18AD78,   /* case 1 hoe (wild forage, cat 27) */
    0x18B083, 0x18B0B1,   /* case 7 axe (cat 31) */
    0x18B801, 0x18B82F,   /* case 8 hammer (cat 30) */
    0x18BC67, 0x18BC95,   /* case 9 sickle (cat 29) */
};
#define CALL_RodIndex      0x181BB6   /* in Fishing_FinalizeCatch */
#define CALL_PickSpecies   0x181BCB
#define CALL_GetActor      0x181D13
#define CALL_TriggerCatch  0x1748D3   /* in the fishing state machine, bait path (state 45) */

#define FISH_WEIGHTS       468        /* fishing manager work: 38 x i16 rod weight table */
#define FISH_WEIGHTS_BYTES 76
#define EQUIP_SLOT1_ITEM   72         /* equipment page: header 24 + slot 1 * 48 = the tool record */

typedef uint64_t (__fastcall *Fn0)(void);
typedef uint64_t (__fastcall *Fn1)(void *);
typedef uint64_t (__fastcall *Fn3)(uint64_t, uint64_t, uint64_t);
typedef uint64_t (__fastcall *Fn7)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

static void *s_toolActor;   /* actor passed to the ApplyToolHit call in progress */
static void *s_fishActor;   /* actor whose fishing state machine is running */
static int   s_weightsSwapped;
static uint8_t s_hostWeights[FISH_WEIGHTS_BYTES];

static uint8_t *inner_of(void *actor) { return actor ? *(uint8_t **)((uint8_t *)actor + ACTOR_INNER) : NULL; }
static void *host_actor(void)         { return RF4V(void *, RVA_g_playerActor); }

/* the guest body, if `actor` is it (never slot 0: while the guest owns a menu it IS slot 0) */
static int is_guest(void *actor)
{
    void *g = mp_guest_body();
    return g && actor == g && actor != host_actor();
}

/* ---- tool hits ---- */

static uint64_t __fastcall apply_hit_hook(uint64_t tile, uint64_t actor, uint64_t kind, uint64_t a4,
                                          uint64_t a5, uint64_t a6, uint64_t a7)
{
    void *prev = s_toolActor;
    uint64_t r;
    s_toolActor = (void *)actor;
    r = ((Fn7)RF4(RVA_TileObject_ApplyToolHit))(tile, actor, kind, a4, a5, a6, a7);
    s_toolActor = prev;
    return r;
}

static uint64_t __fastcall tool_inner_hook(void)
{
    uint64_t r = ((Fn0)RF4(RVA_Player_GetActorInnerOrNull))();   /* keeps the game-not-running gate */
    uint8_t *gi;
    if (r && is_guest(s_toolActor) && (gi = inner_of(s_toolActor)) && *(uint8_t **)(gi + INNER_EQUIP_PAGE))
        return (uint64_t)gi;
    return r;
}

/* ---- fishing ---- */

static void __fastcall fishing_sm_wrapper(void *actor)
{
    void *prev = s_fishActor;
    s_fishActor = actor;
    ((Fn1)RF4(RVA_FishingSM))(actor);
    s_fishActor = prev;
}

static uint8_t *fishing_work(void)
{
    uint8_t *t = RF4V(uint8_t *, RVA_g_fishingMngTask);
    return t ? *(uint8_t **)(t + TASK_WORK_BUFFER) : NULL;
}

static uint64_t __fastcall rod_index_hook(void)
{
    uint64_t r = ((Fn0)RF4(RVA_Fishing_GetEquippedRodIndex))();
    uint8_t *gi, *page, *w, *host, *hinner;
    if (!is_guest(s_fishActor) || !(gi = inner_of(s_fishActor))) return r;
    page = *(uint8_t **)(gi + INNER_EQUIP_PAGE);
    r = page ? (uint32_t)((Fn1)RF4(RVA_Item_GetWithinCategoryIndex))(page + EQUIP_SLOT1_ITEM) : 0;
    /* the species pick that follows reads the rod weight table: build it for the guest's rod */
    if (!s_weightsSwapped && (w = fishing_work()) && (host = (uint8_t *)host_actor()) && (hinner = inner_of(host))) {
        memcpy(s_hostWeights, w + FISH_WEIGHTS, FISH_WEIGHTS_BYTES);
        *(uint8_t **)(host + ACTOR_INNER) = gi;
        ((Fn0)RF4(RVA_Fishing_RecomputeRodWeights))();
        *(uint8_t **)(host + ACTOR_INNER) = hinner;
        s_weightsSwapped = 1;
    }
    return r;
}

static uint64_t __fastcall pick_species_hook(uint64_t out, uint64_t zone, uint64_t buf)
{
    uint64_t r = ((Fn3)RF4(RVA_Fishing_PickSpeciesAndSize))(out, zone, buf);
    uint8_t *w;
    if (s_weightsSwapped) {
        if ((w = fishing_work())) memcpy(w + FISH_WEIGHTS, s_hostWeights, FISH_WEIGHTS_BYTES);
        s_weightsSwapped = 0;
    }
    return r;
}

static uint64_t __fastcall fishing_get_actor_hook(void)
{
    uint64_t r = ((Fn0)RF4(RVA_Player_GetActor))();
    return (r && is_guest(s_fishActor)) ? (uint64_t)s_fishActor : r;
}

static uint64_t __fastcall trigger_catch_hook(uint64_t task, uint64_t id, uint64_t data)
{
    void *h = host_actor();
    if (is_guest(s_fishActor) && h && task == (uint64_t)*(void **)((uint8_t *)h + ACTOR_TASK))
        task = (uint64_t)*(void **)((uint8_t *)s_fishActor + ACTOR_TASK);
    return ((Fn3)RF4(RVA_Action_TriggerAttacker))(task, id, data);
}

/* Point the `lea rcx, FishingSM` at a jmp thunk to the wrapper (bytes and target checked first). */
static int hook_fishing_sm(void)
{
    uint8_t *site = (uint8_t *)RF4(RVA_FishingSM_Lea), *t, expect[7], with[7];
    int32_t disp;
    static const uint8_t lea_rcx[] = { 0x48, 0x8D, 0x0D };
    if (memcmp(site, lea_rcx, 3) || site + 7 + *(int32_t *)(site + 3) != (uint8_t *)RF4(RVA_FishingSM)) {
        mp_log("guest tools: fishing lea at +%X unexpected", RVA_FishingSM_Lea);
        return 0;
    }
    if (!(t = exec_alloc(16))) return 0;
    t[0] = 0xFF; t[1] = 0x25; *(uint32_t *)(t + 2) = 0;          /* jmp [rip+0] */
    *(uint64_t *)(t + 6) = (uint64_t)(uintptr_t)fishing_sm_wrapper;
    memcpy(expect, site, 7);
    memcpy(with, site, 3);
    disp = (int32_t)(t - (site + 7));
    memcpy(with + 3, &disp, 4);
    return patch_bytes(RVA_FishingSM_Lea, expect, with, 7, "guest fishing state machine");
}

void guest_tools_install(void)
{
    int i, ok = 0;
    for (i = 0; i < (int)(sizeof k_hitCallers / sizeof *k_hitCallers); i++)
        ok += hook_call(k_hitCallers[i], RVA_TileObject_ApplyToolHit, (void *)apply_hit_hook);
    for (i = 0; i < (int)(sizeof k_innerSites / sizeof *k_innerSites); i++)
        ok += hook_call(k_innerSites[i], RVA_Player_GetActorInnerOrNull, (void *)tool_inner_hook);
    if (ok != 11) mp_log("guest tools: tool-hit hooks %d/11 (the guest may use the host's tool tier)", ok);

    ok = hook_fishing_sm();
    ok += hook_call(CALL_RodIndex, RVA_Fishing_GetEquippedRodIndex, (void *)rod_index_hook);
    ok += hook_call(CALL_PickSpecies, RVA_Fishing_PickSpeciesAndSize, (void *)pick_species_hook);
    ok += hook_call(CALL_GetActor, RVA_Player_GetActor, (void *)fishing_get_actor_hook);
    ok += hook_call(CALL_TriggerCatch, RVA_Action_TriggerAttacker, (void *)trigger_catch_hook);
    if (ok != 5) mp_log("guest tools: fishing hooks %d/5 (the guest may fish with the host's rod)", ok);
    else mp_log("guest tools: hooks installed");
}
