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
 * Without a session nothing is remembered and every event passes through.
 *
 * Prince Point orders (Eliza's order symbol, map bank 60) run on the PC of the player who orders: op 643
 * ApplyPrinceOrder = Script_DispatchEffectById (+0x21E0E0) -> Effects_DispatchById (+0x1EA3C0) pays (the
 * SUM regions prince_points, lumber_stone, gold) and applies. Every effect writes shared regions except
 * 94 / 95 (typhoon sooner / later: weather work +0x4C, in the host-only region weather_state): a guest's
 * order was paid and then reverted by the host's weather. The call at +0x21E15C goes through order_hook:
 * a guest that paid for 94 / 95 sends M_ORDER and the host moves its own countdown the same way.
 *
 * Overspent purse: gold, lumber, stone and compost are SS_SUM regions with SSF_CLAMP0. Every PC checks
 * a price against its own copy (shop checkout, script payments, orders), so two players spending in
 * one sync window can spend more than the purse held. state_sync keeps the true (negative) sum and the
 * deficit, memory shows 0, and the next earnings on any PC pay it back first (state_sync.c overdraft).
 * requests_tick only tells the players when that happens. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <string.h>
#include "rf4s.h"
#include "patch.h"
#include "requests_core.h"
#include "requests.h"
#include "state_sync.h"
#include "hud.h"

int  monsters_is_mirror_actor(const void *actor);   /* monsters.c */
void mp_send(int peer, int reliable, const void *msg, int len);   /* mp.c */

#define RVA_Reward_LogActorEventAndAwardPP  0x1F1330   /* (actor): PP for the kill, kill ring entry */
#define SITE_CleanupRewardLog               0xA8F5A    /* E8 in Actor_OnDefeatedCleanup (+0xA8E00), rcx = the dead actor */
#define RVA_NpcAi_AdvanceQuestProgress      0x1F23F0   /* NpcAi_AdvanceQuestProgressAndScheduleReaction (ctx, event) */
#define RVA_EventKindTable_Slot15           0x4DB6F8   /* &g_npcAiEventKindDispatchTable_34[15] (table +0x4DB680) */
#define RVA_g_currentSceneContext           0xE3CB10
#define CTX_KILL_RING                       672        /* 16 x 12 B (Reward_LogActorEventAndAwardPP) */
#define CTX_EVENT_QUEUE                     0x1A0      /* g_gameEventQueue +0xE3CCB0, 32 x 8 B */
#define MAX_SKIP                            REQK_RING_SLOTS
#define RVA_Effects_DispatchById            0x1EA3C0   /* (effect, sub) -> 1 paid and applied */
#define SITE_OrderDispatch                  0x21E15C   /* E8 in Script_DispatchEffectById (+0x21E0E0, op 643) */
#define AT_U32(p, off)                      (*(uint32_t *)((uint8_t *)(p) + (off)))
#define RVA_g_weather                       0xE96010   /* -> weather work */
#define WEATHER_TYPHOON                     0x4C       /* u32 1..63: effects 94 (-12) / 95 (+12), Effects_DispatchById +0x1EAF1F */
#define EFF_TYPHOON_SOONER                  94
#define EFF_TYPHOON_LATER                   95

typedef int64_t (__fastcall *RewardLogFn)(void *actor);
typedef char (__fastcall *AdvanceFn)(void *ctx, void *ev);
typedef uint8_t (__fastcall *DispatchFn)(int effect, int sub);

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

/* weather work +0x4C moved as Effects_DispatchById's cases 94 / 95 do (30 without a weather task,
 * clamped to 1..63) */
static void apply_typhoon(int effect)
{
    uint8_t *w = RF4V(uint8_t *, RVA_g_weather);
    int v = (w ? (int)AT_U32(w, WEATHER_TYPHOON) : 30) + (effect == EFF_TYPHOON_SOONER ? -12 : 12);
    if (v < 1) v = 1;
    if (v > 63) v = 63;
    if (w) AT_U32(w, WEATHER_TYPHOON) = (uint32_t)(v & 0x3F);
}

/* E8 at +0x21E15C (Script_DispatchEffectById, op 643) */
static uint8_t __fastcall order_hook(int effect, int sub)
{
    uint8_t r = ((DispatchFn)RF4(RVA_Effects_DispatchById))(effect, sub);
    if (r && (effect == EFF_TYPHOON_SOONER || effect == EFF_TYPHOON_LATER) && !mp_is_host() && mp_session_running()) {
        MsgOrder m;
        m.type = M_ORDER;
        m.effect = (uint8_t)effect;
        mp_send(0, 1, &m, sizeof m);
        mp_log("requests: order %d (typhoon) paid here; the host moves the world's typhoon", effect);
    }
    return r;
}

void requests_on_message(int from, const uint8_t *msg, int len)
{
    uint8_t *w;
    uint32_t was;
    if (len < (int)sizeof(MsgOrder) || msg[0] != M_ORDER || !mp_is_host()) return;
    if (msg[1] != EFF_TYPHOON_SOONER && msg[1] != EFF_TYPHOON_LATER) return;
    w = RF4V(uint8_t *, RVA_g_weather);
    was = w ? AT_U32(w, WEATHER_TYPHOON) : 0;
    apply_typhoon(msg[1]);
    mp_log("requests: player %d ordered %s: typhoon countdown %u -> %u", from,
           msg[1] == EFF_TYPHOON_SOONER ? "typhoon sooner" : "typhoon later", was, w ? AT_U32(w, WEATHER_TYPHOON) : 0);
}

/* the kill-count hooks; 0 = not installed (unexpected code or data): kills count as before */
static int install_kills(void)
{
    static const uint8_t kRewardLog[9] = { 0x40, 0x56, 0x48, 0x83, 0xEC, 0x30, 0x8B, 0x71, 0x08 };
    static const uint8_t kAdvance[12]  = { 0x40, 0x55, 0x53, 0x41, 0x55, 0x48, 0x8B, 0xEC, 0x48, 0x83, 0xEC, 0x70 };
    uint64_t want, mine;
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
    mp_log("requests: kill-count requests advance on the monster authority only");
    return 1;
}

static int install_orders(void)
{
    /* Effects_DispatchById's first bytes and the typhoon case's read of weather +0x4C */
    static const uint8_t kDispatch[8] = { 0x48, 0x89, 0x5C, 0x24, 0x10, 0x55, 0x56, 0x57 };
    static const uint8_t kTyphoon[3]  = { 0x8B, 0x41, 0x4C };   /* +0x1EAF64 mov eax, [rcx+4Ch] */
    if (memcmp(RF4(RVA_Effects_DispatchById), kDispatch, sizeof kDispatch) || memcmp(RF4(0x1EAF64), kTyphoon, sizeof kTyphoon)) {
        mp_log("requests: unexpected Effects_DispatchById bytes; a guest's typhoon order stays local");
        return 0;
    }
    if (!hook_call(SITE_OrderDispatch, RVA_Effects_DispatchById, (void *)order_hook)) return 0;
    mp_log("requests: a guest's typhoon orders go to the host");
    return 1;
}

/* ---- overspent purse: tell the players (the overdraft itself is state_sync's) ---- */
static const struct { const char *region; uint32_t off; const char *unit; } k_purse[] = {
    { "gold", 0, "G" }, { "lumber_stone", 0, "lumber" }, { "lumber_stone", 4, "stone" }, { "compost", 0, "compost" },
};
#define PURSE_N ((int)(sizeof k_purse / sizeof k_purse[0]))
static uint32_t s_prev[PURSE_N], s_told[PURSE_N];

void requests_tick(void)
{
    static uint32_t frame;
    int i;
    if (++frame % 30) return;
    for (i = 0; i < PURSE_N; i++) {
        int r = ss_region_index(k_purse[i].region);
        uint32_t d = r >= 0 ? ss_region_deficit(r, k_purse[i].off) : 0;
        /* two samples in a row: a dip while one PC's earnings are still on their way is no overspend */
        if (d && s_prev[i] && d > s_told[i]) {
            mp_log("requests: shared %s overspent by %u (two players paid at once); the next earnings pay it back", k_purse[i].unit, d);
            if (i == 0) hud_toastf("Spent at the same time: the purse is %u G short. Your next earnings pay it back.", d);
            else hud_toastf("Spent at the same time: %u %s short. The next you get pays it back.", d, k_purse[i].unit);
            s_told[i] = d;
        } else if (!d && s_told[i]) {
            mp_log("requests: shared %s overdraft paid back", k_purse[i].unit);
        }
        if (!d) s_told[i] = 0;
        s_prev[i] = d;
    }
}

/* ---- a request completed twice (2026-10-21 crash) ----
 * Script op 458, Script_VMOp_SpawnNpcQuestRewardPopup (+0x20E610, slot 458 of g_sceneActionHandlerTable
 * +0x4FB790), shows the turned-in request's reward. With no reward record in the scene context yet
 * (+0x88) it takes g_npcQuestRewardTemplates_12u16PerQuest only while the request's "accepted" bit is
 * set (g_npcQuestFlags +6 bit 2, +0xE9AC6A, inside region `requests`), else NULL, and then reads
 * [+0x88]+0x0A (+0x20E6C6): a crash. In a session the bit is shared: another player who turned the
 * request in first cleared it, so this player's own turn-in scene read NULL. The popup is skipped then
 * (the op is done); Quest_OnComplete (+0x218060) tests the same bit and gives nothing again. */
#define RVA_SceneActionTable        0x4FB790
#define OP_QUEST_REWARD_POPUP       458
#define RVA_Op_QuestRewardPopup     0x20E610
#define RVA_g_npcQuestFlags_Active  0xE9AC6A   /* g_npcQuestFlags +6: bit 2 = the current request is accepted */
#define CTX_REWARD_RECORD           0x88
typedef char (__fastcall *ScriptOpFn)(void *ctx, void *vm);
static char __fastcall reward_popup_hook(void *ctx, void *vm)
{
    __try {
        if (ctx && !*(void **)((uint8_t *)ctx + CTX_REWARD_RECORD) && !(RF4V(uint8_t, RVA_g_npcQuestFlags_Active) & 2)) {
            mp_log("requests: reward popup with no accepted request (another player turned it in first); skipped");
            hud_toast("Another player already completed this request.");
            return 0;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return ((ScriptOpFn)RF4(RVA_Op_QuestRewardPopup))(ctx, vm);
}

static int install_reward_guard(void)
{
    static const uint8_t kPopup[5] = { 0x48, 0x89, 0x5C, 0x24, 0x10 };   /* mov [rsp+10h], rbx */
    uint64_t want = (uint64_t)RF4(RVA_Op_QuestRewardPopup), mine = (uint64_t)(void *)reward_popup_hook;
    uint32_t slot = RVA_SceneActionTable + 8u * OP_QUEST_REWARD_POPUP;
    if (memcmp(RF4(RVA_Op_QuestRewardPopup), kPopup, sizeof kPopup) || RF4V(uint64_t, slot) != want) {
        mp_log("requests: op 458 is not Script_VMOp_SpawnNpcQuestRewardPopup; a twice-completed request is not guarded");
        return 0;
    }
    return patch_bytes(slot, (const uint8_t *)&want, (const uint8_t *)&mine, 8, "op 458 (request reward popup guard)");
}

/* Once at load (mp.c). 0 = something not installed: that part behaves as before. */
int requests_install(void)
{
    int ok;
    if (s_installed) return 1;
    s_installed = 1;
    ok = install_kills();
    ok &= install_orders();
    ok &= install_reward_guard();
    return ok;
}
