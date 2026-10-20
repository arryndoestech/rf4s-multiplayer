/* World interaction for the guest body: talking, map exits and knock-out.
 *
 * Everything here runs inside the lockstep tick (hooks on simulation code, plus guest_world_tick)
 * and decides only from simulation state and the two input blocks, so both PCs take the same path.
 * Nothing is gated on mp_is_host(); the guest is identified by its actor (mp_guest_body()).
 *
 * 1. Talking. Player_TickFieldInteraction (+0x166770: talk, gift, pick up, ship, levers, portals) is
 *    called once per frame by Calendar_TimeAdvance (call +0x8566F) for g_playerActor[0]'s inner only,
 *    so the guest could never talk or pick anything up with confirm. The hook runs it a second time
 *    for the guest's inner (it reads the per-actor pad copy, inner +12 held / +16 pressed, and the
 *    per-actor interact candidate inner +1280). A talk queues game event 4 with the NPC in
 *    +0xE3CB30; the event handler (NpcAi_TickOne +0x1F6930) and the talk script use
 *    Player_GetActor() = g_playerActor[0], so the conversation itself is the host's (the NPC faces
 *    the host). No slot-0 swap: the dialogue runs with the world live, and a swap would break the
 *    lead's slot invariants (guest destroyed-check, record hooks, leash). Instead the guest owns the
 *    dialogue's INPUT: guest_world_guest_owns_dialogue() tells the lead to feed the guest's block to
 *    the global pad (and a neutral block to the guest body) while it is up.
 * 2. Map exits. Every map-change start goes through Cutscene_StartDeathSequence(+0x13FCF0)(inner, desc)
 *    with the TOUCHING actor's inner as the transition lead. Calls whose inner belongs to the guest
 *    are dropped (return 0, as the function does when a transition is already running):
 *    warp-zone widget (+0x14050F), dungeon portal (+0x1671CC), tool-use warp (+0x176981), faint
 *    respawn (+0x17A815). Warp points (MOBJ 42) start a hole-fall warp instead:
 *    Actor_BeginHoleFallWarp (+0xAAB40) at +0x14FB7D is dropped for the guest too. The guest just
 *    walks through exits; the host's warp still takes the whole party (guest placed beside the lead).
 * 3. Knock-out. HP 0 -> Actor_TryReviveFromItem (+0xAB170, sites +0xA7302 / +0xA75D8): it would eat a
 *    Recovery Potion from the HOST's bag, else put the global player effect into the death screen
 *    and Actor_FinalizeDeath -> Player_DeathTickCallback (fade, clinic warp or game over). For the
 *    guest the hook skips all that: Actor_FinalizeDeath only (death pose, tick = DeathTickCallback,
 *    untouchable bit 568 0x20), then the faint state byte +576 is parked at 3, a value the callback
 *    never acts on (it acts on 0: fade; 1: warp / game over; 2: revive + event 3). The body stays
 *    "dead" for every game check (Player_IsTickingDeathCallback). After KO_TICKS the guest is revived
 *    beside the host with half HP, the way the callback's state 2 does it, minus its globals. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <string.h>
#include "rf4s.h"
#include "patch.h"
#include "guest_world.h"

/* ---- RF4S.exe RVAs (read from the IDB) ---- */
#define RVA_Player_TickFieldInteraction   0x166770  /* (ActorInner*) */
#define RVA_FieldInteractCallSite         0x8566F   /* E8 in Calendar_TimeAdvance, rcx = g_playerActor[0]->inner or 0 */
#define RVA_Cutscene_StartDeathSequence   0x13FCF0  /* (ActorInner* lead, desc*) -> task or 0: the major transition */
#define RVA_WarpZoneTransitionSite        0x14050F  /* E8 in Collision_HandleEntityHit_TriggerDeathOrUpdateProjectile */
#define RVA_PortalTransitionSite          0x1671CC  /* E8 in Player_TickFieldInteraction (dungeon portals 1003/1005/1007) */
#define RVA_ToolUseTransitionSite         0x176981  /* E8 in Player_TickToolUseAnim */
#define RVA_FaintTransitionSite           0x17A815  /* E8 in Player_DeathTickCallback (clinic respawn) */
#define RVA_Actor_BeginHoleFallWarp       0xAAB40   /* (actor, w, x, y, w5 on stack) */
#define RVA_WarpPointHoleFallSite         0x14FB7D  /* E8 in WarpPoint_OnStepTrigger, rcx = touching actor */
#define RVA_Actor_TryReviveFromItem       0xAB170   /* (actor) -> 1 died, 0 revived by a potion */
#define RVA_TryReviveSite_Faint           0xA7302   /* E8 in Actor_BeginFaintOrDeathSequence */
#define RVA_TryReviveSite_OnHit           0xA75D8   /* E8 in Actor_OnHitDispatchKnockbackOrDefeat */
#define RVA_Actor_FinalizeDeath           0x17A210  /* (actor): death anim, tick = Player_DeathTickCallback */
#define RVA_Player_DeathTickCallback      0x17A440
#define RVA_Player_TickIdle               0x1701A0
#define RVA_Player_AnimEndTransition      0x16F8C0  /* (actor, unused) */
#define RVA_g_gameEventQueue              0xE3CCB0  /* 32 x 8-byte {u16 kind, ...}; kind 0 ends it */
#define RVA_g_currentSceneNpcAiState      0xE3CB18  /* ptr; +0x70 state, 1 = idle */
#define RVA_g_currentDialogueTaskPtr      0xE9CB58  /* dialogue HUD work, NULL when no dialogue box */

#define TASK_TICK            0x38
#define ACTOR_FLAGS16        0x10   /* bit 0x400000 = dungeon portal (Player_TickFieldInteraction) */
#define ACTOR_VEL            112    /* 3 x i32 */
#define ACTOR_Z              80
#define ACTOR_INVULN         164    /* u16 post-revive invulnerability frames */
#define ACTOR_FAINT_STATE    576    /* u8, Player_DeathTickCallback's state */
#define STATS_HP             0      /* i32 */
#define STATS_HP_MAX         8      /* u32 */
#define STATS_W170           170    /* u16 cleared by the no-potion death path */
#define INNER_TARGET         1280   /* interact candidate actor */
#define INNER_STANDING_TILE  1624   /* tile object in front */
#define NPCAI_STATE          0x70
#define EVQ_ENTRIES          32
#define FAINT_PARKED         3
#define KO_TICKS             240    /* 4 s down before the revive */
#define DLG_QUIET_TICKS      20     /* guest ownership lapses after this many ticks with nothing modal */

typedef uint64_t (__fastcall *U64Fn1)(void *);
typedef uint64_t (__fastcall *U64Fn2)(void *, void *);
typedef uint64_t (__fastcall *U64Fn5)(void *, uint64_t, uint64_t, uint64_t, uint64_t);

static void   *s_koActor;          /* guest body while knocked out */
static uint32_t s_koTicks;
static int      s_dlgOwner;        /* 1: the last dialogue/event was started by the guest */
static uint32_t s_dlgQuiet;
static uint32_t s_lastWarpLog;

static void **party(void) { return (void **)RF4(RVA_g_playerActor); }

static void *task_tick(void *actor)
{
    uint8_t *t = *(uint8_t **)((uint8_t *)actor + ACTOR_TASK);
    return t ? *(void **)(t + TASK_TICK) : NULL;
}

/* The guest body, when it sits in a companion slot (not during a guest menu, when it is in slot 0). */
static uint8_t *guest(void)
{
    void **p = party(), *g = mp_guest_body();
    if (!mp_session_running() || !g || g == p[0]) return NULL;
    return (g == p[1] || g == p[2]) ? (uint8_t *)g : NULL;
}

static int event_count(void)
{
    const uint8_t *q = (const uint8_t *)RF4(RVA_g_gameEventQueue);
    int n = 0;
    while (n < EVQ_ENTRIES && *(const uint16_t *)(q + 8 * n)) n++;
    return n;
}

/* Something modal is up: a dialogue box, a running event script, a queued event, a scene, or the
 * host's own input lock (0x40108: menu, talk, event). */
static int modal_up(void)
{
    uint8_t *ai = RF4V(uint8_t *, RVA_g_currentSceneNpcAiState), *h = (uint8_t *)party()[0], *hi;
    if (RF4V(void *, RVA_g_currentDialogueTaskPtr) || RF4V(void *, RVA_g_currentScene)) return 1;
    if (ai && *(uint32_t *)(ai + NPCAI_STATE) != 1) return 1;
    if (event_count()) return 1;
    if (h && (hi = *(uint8_t **)(h + ACTOR_INNER)) && (*(uint32_t *)(hi + INNER_ACTION_FLAGS) & 0x40108)) return 1;
    return 0;
}

/* ------------------------------------------------------------------ 1. talking */

static int guest_may_interact(uint8_t *g)
{
    uint8_t *gi = *(uint8_t **)(g + ACTOR_INNER), *t, *tile;
    if (!gi || s_koActor || task_tick(g) == RF4(RVA_Player_DeathTickCallback)) return 0;
    if (modal_up()) return 0;                       /* the host's interaction (run first) or a dialogue owns this tick */
    t = *(uint8_t **)(gi + INNER_TARGET);
    if (t && (*(uint32_t *)(t + ACTOR_FLAGS16) & 0x400000)) return 0;   /* dungeon portal: arming latches it, so not even that */
    tile = *(uint8_t **)(gi + INNER_STANDING_TILE);
    if (!t && tile && (tile[45] & 0x3F) == 5 && (tile[0] & 0x7F) == 0x55) return 0;  /* grown dungeon crop: Dungeon_BeginArea */
    return 1;
}

static uint64_t __fastcall field_interact_hook(void *inner)
{
    U64Fn1 orig = (U64Fn1)RF4(RVA_Player_TickFieldInteraction);
    int before = event_count();
    uint64_t r = orig(inner);                        /* the host, exactly as before */
    uint8_t *g;
    if (event_count() > before) s_dlgOwner = 0;      /* the host started something */
    if (inner && (g = guest()) != NULL && guest_may_interact(g)) {
        uint8_t *gi = *(uint8_t **)(g + ACTOR_INNER);
        before = event_count();
        orig(gi);
        if (event_count() > before) {
            s_dlgOwner = 1;
            s_dlgQuiet = 0;
            mp_log("tick %u: guest started an interaction (event %u, target %p)", mp_tick(),
                   (unsigned)*(uint16_t *)((uint8_t *)RF4(RVA_g_gameEventQueue) + 8 * before),
                   *(void **)(gi + INNER_TARGET));
        }
    }
    return r;
}

int guest_world_guest_owns_dialogue(void)
{
    return mp_session_running() && s_dlgOwner && modal_up();
}

void guest_world_neutral_pad(uint8_t *block)
{
    memset(block + (0xE98D10 - RVA_PadBlock), 0, 0x0C);   /* released / pressed / held edges */
    memset(block + (0xE98D38 - RVA_PadBlock), 0, 4);      /* high bits */
    memset(block + (0xE98D48 - RVA_PadBlock), 0, 0x14);   /* key bits, analog bits, sticks */
}

/* ------------------------------------------------------------------ 2. map exits */

static int inner_is_guest(void *inner)
{
    uint8_t *g = guest();
    return g && inner && *(void **)inner == g;
}

static void log_blocked(const char *what)
{
    if (mp_tick() - s_lastWarpLog >= 60 || !s_lastWarpLog) {
        s_lastWarpLog = mp_tick() ? mp_tick() : 1;
        mp_log("tick %u: guest %s ignored (only the host leads map changes)", mp_tick(), what);
    }
}

static uint64_t __fastcall transition_hook(void *inner, void *desc)
{
    if (inner_is_guest(inner)) { log_blocked("map transition"); return 0; }
    return ((U64Fn2)RF4(RVA_Cutscene_StartDeathSequence))(inner, desc);
}

static uint64_t __fastcall holefall_hook(void *actor, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    if (actor && actor == guest()) { log_blocked("warp point"); return 0; }
    return ((U64Fn5)RF4(RVA_Actor_BeginHoleFallWarp))(actor, a2, a3, a4, a5);
}

/* ------------------------------------------------------------------ 3. knock-out */

static uint64_t __fastcall try_revive_hook(void *actor)
{
    uint8_t *a = (uint8_t *)actor, *st;
    if (!a || a != guest()) return ((U64Fn1)RF4(RVA_Actor_TryReviveFromItem))(actor);
    if (s_koActor == a) return 1;                    /* already down */
    st = *(uint8_t **)(a + ACTOR_STATS);
    if (st) *(uint16_t *)(st + STATS_W170) = 0;
    memset(a + ACTOR_VEL, 0, 12);
    *(int32_t *)(a + ACTOR_Z) = 0;
    ((U64Fn1)RF4(RVA_Actor_FinalizeDeath))(a);       /* pose, tick = Player_DeathTickCallback, 568 |= 0x20 */
    a[ACTOR_FAINT_STATE] = FAINT_PARKED;             /* no fade, no clinic warp, no game over */
    s_koActor = a;
    s_koTicks = 0;
    mp_log("tick %u: guest knocked out (revive in %d ticks)", mp_tick(), KO_TICKS);
    return 1;                                        /* "died": the caller stops its own handling */
}

int guest_world_guest_is_down(void) { return s_koActor != NULL; }

static int can_revive(void)
{
    uint8_t *h = (uint8_t *)party()[0];
    uint32_t f = RF4V(uint32_t, RVA_g_globalGameStateFlags);
    if (f & (GSF_FADE | GSF_ARRIVING | 0x401000)) return 0;
    if (RF4V(void *, RVA_g_currentScene) || !h) return 0;
    return task_tick(h) != RF4(RVA_Player_DeathTickCallback);   /* the host is down: its own respawn comes first */
}

static void revive_guest(uint8_t *g)
{
    uint8_t *h = (uint8_t *)party()[0], *task = *(uint8_t **)(g + ACTOR_TASK), *st = *(uint8_t **)(g + ACTOR_STATS);
    int32_t hp;
    *(void **)(task + TASK_TICK) = RF4(RVA_Player_TickIdle);          /* Player_DeathTickCallback state 2, */
    ((U64Fn2)RF4(RVA_Player_AnimEndTransition))(g, NULL);            /* without BGM, event 3 and map work */
    *(uint32_t *)(g + ACTOR_CONTROL_FLAGS) &= ~0x20u;
    *(uint32_t *)(g + ACTOR_FACING) = 0;
    if (st) {
        hp = (int32_t)(*(uint32_t *)(st + STATS_HP_MAX) / 2);
        *(int32_t *)(st + STATS_HP) = hp > 0 ? hp : 1;
    }
    *(uint16_t *)(g + ACTOR_INVULN) = 90;
    memset(g + ACTOR_VEL, 0, 12);
    *(int32_t *)(g + ACTOR_Z) = 0;
    *(int32_t *)(g + ACTOR_X) = *(int32_t *)(h + ACTOR_X) + 0x8000;   /* beside the host, like the spawn */
    *(int32_t *)(g + ACTOR_Y) = *(int32_t *)(h + ACTOR_Y);
    mp_log("tick %u: guest revived beside the host (hp %d)", mp_tick(), st ? *(int32_t *)(st + STATS_HP) : -1);
}

void guest_world_tick(void)
{
    uint8_t *g;
    if (!mp_session_running()) { s_koActor = NULL; s_dlgOwner = 0; return; }
    g = guest();

    /* knock-out */
    if (s_koActor) {
        void **p = party();
        if (s_koActor == p[0]) {
            /* in slot 0 (should not happen: the lead blocks the guest menu while down): wait */
        } else if (s_koActor != p[1] && s_koActor != p[2]) {
            mp_log("tick %u: knocked-out guest body is gone", mp_tick());
            s_koActor = NULL;
        } else if (task_tick(s_koActor) != RF4(RVA_Player_DeathTickCallback)) {
            mp_log("tick %u: guest revived by the game (transition)", mp_tick());   /* a host warp sets hp 1 and idles it */
            s_koActor = NULL;
        } else if (++s_koTicks >= KO_TICKS && can_revive()) {
            revive_guest((uint8_t *)s_koActor);
            s_koActor = NULL;
        }
    } else if (g && task_tick(g) == RF4(RVA_Player_DeathTickCallback) && g[ACTOR_FAINT_STATE] <= 1) {
        g[ACTOR_FAINT_STATE] = FAINT_PARKED;          /* a death path that bypassed the hook */
        s_koActor = g;
        s_koTicks = 0;
        mp_log("tick %u: guest found in the death tick; parked", mp_tick());
    }

    /* dialogue ownership lapses once nothing modal has been up for a while */
    if (s_dlgOwner) {
        if (modal_up()) s_dlgQuiet = 0;
        else if (++s_dlgQuiet > DLG_QUIET_TICKS) s_dlgOwner = 0;
    }
}

/* ------------------------------------------------------------------ install */

void guest_world_install(void)
{
    static const struct { uint32_t site, target; void *dest; const char *what; } h[] = {
        { RVA_FieldInteractCallSite,   RVA_Player_TickFieldInteraction, (void *)field_interact_hook, "field interaction" },
        { RVA_WarpZoneTransitionSite,  RVA_Cutscene_StartDeathSequence, (void *)transition_hook,     "warp zone" },
        { RVA_PortalTransitionSite,    RVA_Cutscene_StartDeathSequence, (void *)transition_hook,     "dungeon portal" },
        { RVA_ToolUseTransitionSite,   RVA_Cutscene_StartDeathSequence, (void *)transition_hook,     "tool-use warp" },
        { RVA_FaintTransitionSite,     RVA_Cutscene_StartDeathSequence, (void *)transition_hook,     "faint respawn" },
        { RVA_WarpPointHoleFallSite,   RVA_Actor_BeginHoleFallWarp,     (void *)holefall_hook,       "warp point" },
        { RVA_TryReviveSite_Faint,     RVA_Actor_TryReviveFromItem,     (void *)try_revive_hook,     "revive (faint)" },
        { RVA_TryReviveSite_OnHit,     RVA_Actor_TryReviveFromItem,     (void *)try_revive_hook,     "revive (hit)" },
    };
    int i, ok = 0;
    for (i = 0; i < (int)(sizeof h / sizeof h[0]); i++) {
        if (hook_call(h[i].site, h[i].target, h[i].dest)) ok++;
        else mp_log("guest_world: %s hook at +%X FAILED", h[i].what, h[i].site);
    }
    mp_log("guest_world: %d/%d hooks installed", ok, (int)(sizeof h / sizeof h[0]));
}
