/* guest_sleep.c - beds and sleeping with a guest body present (multiplayer feature).
 *
 * Rules (user design, 2026-10-20):
 *  1. Only the host saves. The guest body has no path to the save menu: the field interaction
 *     dispatcher Player_TickFieldInteraction (+0x166770) runs only for g_playerActor[0] (its one
 *     caller, Calendar_TimeAdvance, passes slot 0's ActorInner at +0x8566F), so the guest never starts
 *     the diary (OpenMenu(1=Save), bank 1120 key 2409) or bed scenes. Player_OpenMenuByKind kind 4
 *     (Trigger_SaveMenu) has no caller in the exe (FMenu_HandleBagButtonPress passes 1/2, mp.c passes 5).
 *     This file only adds a "waiting in bed" state for the guest; it never runs a save or sleep for it.
 *  2. The night passes only when everyone is in bed. Using a bed puts that player into "waiting in
 *     bed": its input is frozen (pre-tick wrapper) until it presses cancel or moves the stick (after
 *     having let go once), or opens a menu. When host and guest both wait, the host's own bed scene is
 *     started ("Call it a day?" -> SleepInBed(1) -> Bed_TickSleepSequence -> Player_SleepInBed), i.e.
 *     the game's normal sleep runs for the host. The guest stays frozen until that scene ends.
 *  Without a guest body every hook passes straight through (behaviour unchanged).
 *
 * Beds:
 *  - Home beds are furniture items 327 OBJ_BED_00 / 328 (double bed); furniture actor id = item + 2048
 *    (TileObject_EnsureDefaultFurnitureObjects +0x190E60), so actor+8 = 2375 / 2376. rf3.mc global
 *    bank 1120 type-2 triggers 2375 and 2376 run the "Call it a day?" scene that ends in SleepInBed(1).
 *    Host: the bed interaction (Npc_OnInteract_QueueEventByStoryGate at three call sites in
 *    Player_TickFieldInteraction) is held back while the guest is not in bed. Guest: confirm (0x200 in
 *    ActorInner+0x10) with its own interact candidate (ActorInner+1280, set per body by the hit
 *    callback Player_HitCb_TrackNearestInteractTarget +0x1675B0) on a bed actor.
 *  - Every other SleepInBed(1) (e.g. the inn's "It's a guest bed.", bank 152, and the dev menu): the
 *    op-204 handler (g_sceneActionHandlerTable[204] = Bed_TickSleepSequence +0x205CC0) keeps the host
 *    waiting inside the op until the guest presses confirm within reach of the same bed (the current
 *    interaction target, RF4S.exe+0xE3CB30). Host cancel there ends the op without sleeping (in
 *    bank 152 the next statement is RET). SleepInBed(0) (story sleeps) is never held.
 *  - While Player_SleepInBed runs, the guest body is taken out of the party arrays: the function's
 *    companion loop would otherwise send a char-id-0 body to Companion_SyncToScene when married
 *    (-> MonsterFarm_RecallCompanionAndRehome). The guest is healed (HP, RP, status bits) afterwards,
 *    the same as the host.
 *
 * Determinism: everything here reads lockstep state only (actors, the P0 global pad block, the guest's
 * ActorInner input mirrored from its P1 block) and runs in the lockstep tick or inside task ticks.
 * mp_is_host() is not used. */
#include <windows.h>
#include <stdint.h>
#include <string.h>
#include "rf4s.h"
#include "patch.h"

/* ---- RF4S.exe RVAs (read from the IDB 2026-10-20) ---- */
#define RVA_Npc_OnInteract_QueueEventByStoryGate 0x1F4170   /* char (Actor_t *target): queue game event 4 */
#define RVA_InteractSite_A        0x166CEA   /* E8 in Player_TickFieldInteraction (talk / object branch) */
#define RVA_InteractSite_B        0x166F60   /* E8 (flags 0x200000 objects: furniture incl. beds) */
#define RVA_InteractSite_C        0x167022   /* E8 (flags 0x2000, ids 512..999) */
#define RVA_Player_SleepInBed     0x1EF6E0   /* the overnight handler */
#define RVA_SleepSite_Immediate   0x205E58   /* E8 in Bed_TickSleepSequence, SleepInBed(0) path */
#define RVA_SleepSite_Sequence    0x206633   /* E8 in Bed_TickSleepSequence, state 4 */
#define RVA_Bed_TickSleepSequence 0x205CC0   /* op 204 SleepInBed handler (scene_ctx, vm) */
#define RVA_ActionTable_Op204     0x4DBDF0   /* &g_sceneActionHandlerTable[204] (table +0x4DB790) */
#define RVA_g_interactTarget      0xE3CB30   /* Actor_t* written by Npc_OnInteract_QueueEventByStoryGate */
#define RVA_Actor_DecrementHP     0xB1C60    /* (actor, int amount) */
#define RVA_Combat_ApplyDamage_RpThenHp 0xB1DB0  /* (actor, int amount_q12, int) */

#define ACTOR_CHAR_ID       0x08     /* u32 (players: 0) */
#define ACTOR_STATUS_BITS   0xB4     /* Player_SleepInBed clears the low 6 bits */
#define STATS_HP_MAX        0x08
#define STATS_RP_MAX        0x0C
#define INNER_HELD          0x0C     /* held key bits (pad +0xE98D48) */
#define INNER_PRESSED       0x10     /* pressed key bits (pad +0xE98D4C) */
#define INNER_STICK_X       0x24     /* i32 copies of the i16 stick words */
#define INNER_STICK_Y       0x28
#define INNER_INPUT_FIRST   0x0C     /* held .. previous stick: what the game clears for locked input */
#define INNER_INPUT_END     0x34
#define INNER_MOVE_BITS     0x4A     /* u16, bit 0x20 = stick deflected this tick */
#define INNER_INTERACT_CAND 1280     /* Actor_t* nearest interaction candidate */
#define SCENE_STATE_BYTE    161      /* Bed_TickSleepSequence state (0 = not started) */
#define CTL_RUN_FLAG        0x800000u
#define ACT_LOCKED          0x40108u /* menu / talk / event */
#ifndef BTN_CONFIRM
#define BTN_CONFIRM         0x200    /* confirm (Return) in the held/pressed key words */
#endif
#define BED_SINGLE          2375     /* item 327 + 2048 */
#define BED_DOUBLE          2376     /* item 328 + 2048 */
#define BED_REACH           (48 << 12)
#define BED_REACH_FALLBACK  (64 << 12)
#define STICK_MOVE_SQ       (60 * 60)
#define SCENE_START_TIMEOUT 180

typedef uint64_t (__fastcall *ActorRetFn)(void *actor);
typedef uint64_t (__fastcall *SleepFn)(uint64_t a, uint64_t b, uint64_t c, uint64_t d);
typedef uint64_t (__fastcall *OpFn)(void *ctx, void *vm);
typedef uint64_t (__fastcall *HpFn)(void *actor, int amount);
typedef uint64_t (__fastcall *RpFn)(void *actor, int amount, int flag);

enum { P_HOST, P_GUEST };
enum { PH_NONE, PH_PENDING, PH_RUNNING };

static struct {
    void *actor;
    int   waiting, armed, cancelReq;
} s_p[2];
static void    *s_bed;           /* the host's bed actor (home bed) */
static void    *s_mapTask;       /* map at the time somebody went to bed */
static int      s_phase;
static uint32_t s_phaseTick;
static int      s_opWait, s_opArmed;   /* host held inside op 204 (fallback beds) */
static void    *s_opBed;
static int      s_installed;

static void **party(void)  { return (void **)RF4(RVA_g_playerActor); }
static uint8_t *inner_of(void *a) { return a ? *(uint8_t **)((uint8_t *)a + ACTOR_INNER) : NULL; }
static void *scene(void)   { return RF4V(void *, RVA_g_currentScene); }
static int scene_active(void) { uint8_t *s = (uint8_t *)scene(); return s && s[4]; }

static int active(void) { return mp_session_running() && mp_guest_body() && party()[0]; }

static int near_actor(void *a, void *b, int32_t reach)
{
    int32_t dx, dy;
    if (!a || !b) return 0;
    dx = *(int32_t *)((uint8_t *)a + ACTOR_X) - *(int32_t *)((uint8_t *)b + ACTOR_X);
    dy = *(int32_t *)((uint8_t *)a + ACTOR_Y) - *(int32_t *)((uint8_t *)b + ACTOR_Y);
    return dx <= reach && dx >= -reach && dy <= reach && dy >= -reach;
}

static int is_home_bed(void *a)
{
    uint32_t id;
    if (!a) return 0;
    id = *(uint32_t *)((uint8_t *)a + ACTOR_CHAR_ID);
    return id == BED_SINGLE || id == BED_DOUBLE;
}

static void set_waiting(int who, void *actor, int on, const char *why)
{
    if (s_p[who].waiting == on && (!on || s_p[who].actor == actor)) return;
    s_p[who].actor = actor;
    s_p[who].waiting = on;
    s_p[who].armed = 0;
    s_p[who].cancelReq = 0;
    if (on && !s_mapTask) s_mapTask = RF4V(void *, RVA_g_currentMapTask);
    mp_log("tick %u: %s %s bed (%s)", mp_tick(), who == P_HOST ? "host" : "guest", on ? "waits in" : "leaves", why);
}

static void clear_all(const char *why)
{
    if (!s_p[0].waiting && !s_p[1].waiting && !s_opWait && s_phase == PH_NONE) return;
    mp_log("tick %u: bed state cleared (%s)", mp_tick(), why);
    memset(s_p, 0, sizeof s_p);
    s_bed = s_mapTask = s_opBed = NULL;
    s_phase = PH_NONE;
    s_opWait = s_opArmed = 0;
}

/* ------------------------------------------------------------------ pre-tick wrapper (input freeze) */

/* one slot per role: [P_HOST] the host body's task, [P_GUEST] the guest body's task */
static struct { uint8_t *task; PreTickFn saved; } s_wrapped[2];

static PreTickFn saved_for(uint8_t *task)
{
    int i;
    for (i = 0; i < 2; i++) if (s_wrapped[i].task == task && s_wrapped[i].saved) return s_wrapped[i].saved;
    return (PreTickFn)RF4(RVA_Player_PreTick);
}

static void freeze_input(uint8_t *actor, uint8_t *in)
{
    memset(in + INNER_INPUT_FIRST, 0, INNER_INPUT_END - INNER_INPUT_FIRST);
    *(uint16_t *)(in + INNER_MOVE_BITS) &= 0xFFDF;
    *(uint32_t *)(actor + ACTOR_CONTROL_FLAGS) &= ~CTL_RUN_FLAG;
}

/* Is the guest pressing confirm at a bed right now? (its input was just mirrored) */
static int guest_wants_bed(uint8_t *g, uint8_t *in)
{
    void *cand;
    if (!(*(uint32_t *)(in + INNER_PRESSED) & BTN_CONFIRM)) return 0;
    if (RF4V(uint32_t, RVA_g_globalGameStateFlags) & GSF_FADE) return 0;
    if (*(uint32_t *)(in + INNER_ACTION_FLAGS) & ACT_LOCKED) return 0;
    cand = *(void **)(in + INNER_INTERACT_CAND);
    if (is_home_bed(cand) && near_actor(g, cand, BED_REACH)) return 1;
    if (s_opWait && near_actor(g, s_opBed, BED_REACH_FALLBACK)) return 1;
    if (s_p[P_HOST].waiting && near_actor(g, s_bed, BED_REACH_FALLBACK)) return 1;
    return 0;
}

static void __fastcall sleep_pretick(void *actorv)
{
    uint8_t *actor = (uint8_t *)actorv, *in;
    int who;
    saved_for(*(uint8_t **)(actor + ACTOR_TASK))(actorv);
    if (!active() || !(in = inner_of(actor))) return;
    who = actorv == mp_guest_body() ? P_GUEST : actorv == party()[0] ? P_HOST : -1;
    if (who < 0) return;
    if (who == P_GUEST && !s_p[P_GUEST].waiting && (s_phase == PH_NONE || s_opWait) && guest_wants_bed(actor, in)) {
        set_waiting(P_GUEST, actorv, 1, s_opWait ? "joined the host's bed" : "confirm at a bed");
        freeze_input(actor, in);
        return;
    }
    if (!s_p[who].waiting || s_p[who].actor != actorv) return;
    {   /* cancel: hold cancel or move the stick, after having let go of both once */
        int32_t x = *(int32_t *)(in + INNER_STICK_X), y = *(int32_t *)(in + INNER_STICK_Y);
        int moved = x * x + y * y >= STICK_MOVE_SQ;
        int cancel = (*(uint32_t *)(in + INNER_HELD) & BTN_CANCEL) != 0;
        if (!moved && !cancel) s_p[who].armed = 1;
        else if (s_p[who].armed && (who == P_HOST || s_phase == PH_NONE)) s_p[who].cancelReq = 1;
    }
    freeze_input(actor, in);
}

/* Wrap the body's Task_t+0x30. The host's must still be the game's own pre-tick; the guest's must
 * already be mp.c's wrapper (otherwise mp.c would no longer recognise it and the guest's input
 * would never reach the body). */
static void wrap(void *actorv, int guest)
{
    uint8_t *task;
    void *cur;
    int slot = guest ? P_GUEST : P_HOST;
    if (!actorv || !(task = *(uint8_t **)((uint8_t *)actorv + ACTOR_TASK))) return;
    cur = *(void **)(task + TASK_HOOK_PRE_TICK);
    if (cur == (void *)sleep_pretick || !cur) return;
    if (guest ? cur == RF4(RVA_Player_PreTick) : cur != RF4(RVA_Player_PreTick)) return;
    s_wrapped[slot].task = task;
    s_wrapped[slot].saved = (PreTickFn)cur;
    *(void **)(task + TASK_HOOK_PRE_TICK) = (void *)sleep_pretick;
}

/* ------------------------------------------------------------------ hooks */

/* Player_TickFieldInteraction -> Npc_OnInteract_QueueEventByStoryGate(target): the host uses something.
 * Returns the original's value (it always returns 1; held-back interactions return 1 too). */
static uint64_t __fastcall interact_hook(void *target)
{
    void *host = party()[0];
    if (active() && is_home_bed(target) && !s_p[P_GUEST].waiting && s_phase == PH_NONE && !scene_active()) {
        s_bed = target;
        set_waiting(P_HOST, host, 1, "home bed, guest not in bed yet");
        return 1;
    }
    return ((ActorRetFn)RF4(RVA_Npc_OnInteract_QueueEventByStoryGate))(target);
}

/* Bed_TickSleepSequence -> Player_SleepInBed: keep the guest body out of the party arrays (its
 * companion loop would dismiss / rehome a char-id-0 body), then heal it like the host. */
static uint64_t __fastcall sleep_hook(uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    void **p = party(), **inn = (void **)RF4(RVA_g_partyInner);
    uint8_t *g = (uint8_t *)(mp_session_running() ? mp_guest_body() : NULL), *st;
    void *savedInner = NULL;
    uint64_t r;
    int k = 0;
    if (g) for (k = 1; k < 3; k++) if (p[k] == g) break;
    if (!g || k == 3) return ((SleepFn)RF4(RVA_Player_SleepInBed))(a, b, c, d);
    savedInner = inn[k];
    p[k] = NULL; inn[k] = NULL;
    r = ((SleepFn)RF4(RVA_Player_SleepInBed))(a, b, c, d);
    p[k] = g; inn[k] = savedInner;
    if ((st = *(uint8_t **)(g + ACTOR_STATS)) != NULL) {
        ((HpFn)RF4(RVA_Actor_DecrementHP))(g, -*(int32_t *)(st + STATS_HP_MAX));
        ((RpFn)RF4(RVA_Combat_ApplyDamage_RpThenHp))(g, -(*(int32_t *)(st + STATS_RP_MAX) << 12), 0);
    }
    *(uint32_t *)(g + ACTOR_STATUS_BITS) &= ~0x3Fu;
    mp_log("tick %u: night passed; guest body kept out of the companion pass and healed", mp_tick());
    return r;
}

/* The op's argument, read exactly as Bed_TickSleepSequence reads it (vm +52 top, vm +40 stack). */
static int op_arg(uint8_t *vm)
{
    uint32_t top, argc;
    uint32_t *stk;
    if (!vm) return 0;
    top = *(uint32_t *)(vm + 52);
    stk = *(uint32_t **)(vm + 40);
    if (!top || !stk) return 0;
    argc = stk[top - 1];
    if (!argc || top < 2 * argc + 1) return 0;
    return (int)stk[top - 3];
}

/* g_sceneActionHandlerTable[204]: SleepInBed(cinematic). A cinematic sleep (arg != 0) that has not
 * started yet waits here while a guest body exists and is not in bed. Returns the handler's value:
 * nonzero = still running (called again next frame), 0 = done. */
static uint64_t __fastcall bed_op_hook(void *ctx, void *vm)
{
    uint8_t *pad = (uint8_t *)RF4(RVA_PadBlock);
    if (active() && ctx && ((uint8_t *)ctx)[SCENE_STATE_BYTE] == 0 && op_arg((uint8_t *)vm) && !s_p[P_GUEST].waiting) {
        int cancel = (*(uint32_t *)(pad + PAD_HELD_LO) & BTN_CANCEL) != 0;   /* P0's input on both PCs */
        if (!s_opWait) {
            s_opWait = 1;
            s_opArmed = 0;
            s_opBed = RF4V(void *, RVA_g_interactTarget);
            if (!s_mapTask) s_mapTask = RF4V(void *, RVA_g_currentMapTask);
            mp_log("tick %u: host waits in bed (scene SleepInBed, bed %p); guest not in bed yet", mp_tick(), s_opBed);
        }
        if (!cancel) s_opArmed = 1;
        else if (s_opArmed) {
            s_opWait = 0;
            s_opBed = NULL;
            mp_log("tick %u: host left the bed (cancel); no sleep", mp_tick());
            return 0;
        }
        return 1;
    }
    if (s_opWait) { s_opWait = 0; s_opBed = NULL; }
    return ((OpFn)RF4(RVA_Bed_TickSleepSequence))(ctx, vm);
}

/* ------------------------------------------------------------------ per tick */

void guest_sleep_tick(void)
{
    void *host = party()[0], *g = mp_guest_body();
    if (!s_installed) return;
    if (!mp_session_running() || !g || !host) { clear_all("no guest body"); return; }
    wrap(host, 0);
    wrap(g, 1);

    if (s_p[P_GUEST].waiting && s_p[P_GUEST].actor != g) set_waiting(P_GUEST, NULL, 0, "body changed");
    if (s_p[P_HOST].waiting && s_p[P_HOST].actor != host) set_waiting(P_HOST, NULL, 0, "body changed");
    if (s_mapTask && RF4V(void *, RVA_g_currentMapTask) != s_mapTask) { clear_all("map changed"); return; }

    if (s_p[P_HOST].waiting) {
        uint8_t *hi = inner_of(host);
        if (s_p[P_HOST].cancelReq) set_waiting(P_HOST, NULL, 0, "cancel");
        else if ((hi && (*(uint32_t *)(hi + INNER_ACTION_FLAGS) & ACT_LOCKED))
                 || (RF4V(uint32_t, RVA_g_globalGameStateFlags) & GSF_FIELD_MENU))
            set_waiting(P_HOST, NULL, 0, "menu or event");
    }
    if (s_p[P_GUEST].waiting && s_p[P_GUEST].cancelReq) set_waiting(P_GUEST, NULL, 0, "cancel");

    switch (s_phase) {
    case PH_PENDING:
        if (scene()) { s_phase = PH_RUNNING; s_phaseTick = mp_tick(); }
        else if (mp_tick() - s_phaseTick > SCENE_START_TIMEOUT) { clear_all("bed scene did not start"); return; }
        break;
    case PH_NONE:
        if (s_p[P_GUEST].waiting && scene()) { s_phase = PH_RUNNING; s_phaseTick = mp_tick(); }
        break;
    case PH_RUNNING:
        if (!scene()) { clear_all("scene over"); return; }
        break;
    }

    if (s_phase == PH_NONE && s_p[P_HOST].waiting && s_p[P_GUEST].waiting && s_bed && !scene()
        && !(RF4V(uint32_t, RVA_g_globalGameStateFlags) & GSF_FADE)) {
        mp_log("tick %u: both players in bed: starting the host's bed scene", mp_tick());
        set_waiting(P_HOST, NULL, 0, "both in bed");
        s_phase = PH_PENDING;
        s_phaseTick = mp_tick();
        ((ActorRetFn)RF4(RVA_Npc_OnInteract_QueueEventByStoryGate))(s_bed);
    }
}

/* ------------------------------------------------------------------ install */

void guest_sleep_install(void)
{
    static const uint32_t interactSites[3] = { RVA_InteractSite_A, RVA_InteractSite_B, RVA_InteractSite_C };
    static const uint32_t sleepSites[2] = { RVA_SleepSite_Immediate, RVA_SleepSite_Sequence };
    uint64_t oldOp = (uint64_t)(uintptr_t)RF4(RVA_Bed_TickSleepSequence), newOp = (uint64_t)(uintptr_t)bed_op_hook;
    int i, ok = 0;

    /* verify every site before touching any */
    for (i = 0; i < 3; i++) {
        uint8_t *s = g_base + interactSites[i];
        if (s[0] != 0xE8 || s + 5 + *(int32_t *)(s + 1) != g_base + RVA_Npc_OnInteract_QueueEventByStoryGate) break;
    }
    if (i < 3) { mp_log("guest_sleep: interaction site +%X does not match; feature off", interactSites[i]); return; }
    for (i = 0; i < 2; i++) {
        uint8_t *s = g_base + sleepSites[i];
        if (s[0] != 0xE8 || s + 5 + *(int32_t *)(s + 1) != g_base + RVA_Player_SleepInBed) break;
    }
    if (i < 2) { mp_log("guest_sleep: sleep site +%X does not match; feature off", sleepSites[i]); return; }
    if (memcmp(g_base + RVA_ActionTable_Op204, &oldOp, 8)) { mp_log("guest_sleep: op 204 slot does not match; feature off"); return; }

    for (i = 0; i < 3; i++) ok += hook_call(interactSites[i], RVA_Npc_OnInteract_QueueEventByStoryGate, (void *)interact_hook);
    for (i = 0; i < 2; i++) ok += hook_call(sleepSites[i], RVA_Player_SleepInBed, (void *)sleep_hook);
    ok += patch_bytes(RVA_ActionTable_Op204, (const uint8_t *)&oldOp, (const uint8_t *)&newOp, 8, "op 204 SleepInBed handler");
    s_installed = 1;
    mp_log("guest_sleep: %d/6 hooks installed", ok);
}
