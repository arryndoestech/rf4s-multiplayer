/* Story / one-shot event tokens: one PC at a time per event (DESIGN.md).
 *
 * Every hook here runs on the game thread. RVAs were read from the RF4S.exe IDB (2026-10-20,
 * read-only); every call site is byte-checked by hook_call before it is redirected. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "patch.h"
#include "rf4s.h"
#include "events.h"
#include "netguard.h"

/* monsters.c (v4): is another player's boss fight running on this PC's place? (1 / 2 yes, 3 the authority here already won it and stayed, 0 no, -1 unknown yet) */
int monsters_boss_fight_state(void);
int mp_player_index(void);   /* mp.c */
int mp_world_ready(void);    /* mp.c */
int mp_local_scene(int talkToo);
/* relations.c (task hearts): the wedding, married-life and newlywed town events (banks 107..143) are the host's */
int  relations_hosts_town_event(int bank);
void relations_town_event_refused(int bank);

/* hud_toast may not exist yet: without a definition the linker uses the fallback below. */
#pragma comment(linker, "/alternatename:hud_toast=events_toast_fallback")
void events_toast_fallback(const char *utf8);

/* ------------------------------------------------------------------ RF4S.exe addresses */

#define RVA_NpcAi_StartEventScriptAtPc   0x1F60C0   /* (scene_ctx, bank_slot 0/1/2, pc, step_now) */
#define RVA_NpcAi_StepScriptActionSM     0x23FAB0   /* NpcAi_StepScriptActionStateMachine(vm, frame_delta) */
#define RVA_MycfBankSlot_LoadBank        0x23F9C0   /* (slot, bank_index) -> bool */
#define RVA_g_currentSceneContext        0xE3CB10   /* scene context block (TickOneActor passes its address) */
#define RVA_g_gameEventQueue             0xE3CCB0   /* = context +0x1A0: 32 x 8-byte game events, kind u16 at +0 */
#define RVA_Toast_SpawnInstantMessage    0x4BF20
#define RVA_SceneActionTable             0x4DB790   /* g_sceneActionHandlerTable: 702 x ScriptVMOpFn(ctx, vm) */
#define RVA_GameFlags_ReadField          0x1D74B0   /* (int *out, char buf_sel, int bit, int width) -> ok */
#define GF_REG_SUBEV_RSV                 153        /* 9-bit reserved town event (bank) */
#define GF_REG_SUBEV_NOW                 162        /* 9-bit running town event (bank) */

/* scene context block (+0xE3CB10) */
#define CTX_SCENE          0x00    /* SceneState_t* */
#define CTX_VM             0x08    /* g_currentSceneNpcAiState: the scene VM */
#define CTX_PENDING_PC     0x10    /* g_scenePendingEventPc: pc game event 14 runs in the map bank */
#define CTX_POST_FLAGS     0x38    /* +56 bit 0x40: a post-cutscene follow-up is pending (game event 28 clears it) */
#define CTX_POST_MODE      0x39    /* +57 bits 0..1: game event 28's mode (0 map bank, 1 thrown item, 2 story) */
#define CTX_PREV_EVENT     0x42    /* +66 u16: the warp / cutscene event id game event 28 looks its follow-up up by */
#define CTX_CONTROL        0x74    /* g_sceneControlFlags; 0x300200 = no game event is popped */
#define CTX_AUX            0x78    /* g_sceneAuxControlFlags; bit 0 = "box fired" (event 14 clears it) */
/* SceneState_t */
#define SCENE_TYPE_SLOTS   0xB8    /* entry-type table size (header word 14, 74) */
#define SCENE_TAIL_SLOT    0xD8    /* MycfBankSlot_t* of the map bank */
/* MycfBankSlot_t (32 B) */
#define SLOT_SCENE         0x00
#define SLOT_KIND          0x08    /* 0 global, 1 primary, 2 map (tail) */
#define SLOT_INDEX         0x0C    /* bank index in that table */
#define SLOT_BUF           0x10
#define SLOT_SIZE          0x18
#define SLOT_LOADED        0x1C
/* ScriptVMContext_t (144 B) */
#define VM_BANK            0x20    /* MycfBankSlot_t* */
#define VM_STACK_TOP       0x34
#define VM_PC              0x3C
#define VM_STATE           0x70    /* 1 idle, 2 waiting (countdown), 3 in a statement, 4 running, 5 halted */
#define VM_WAIT            0x78    /* countdown, -200 per frame in NpcAi_PerFrameTick */
#define VM_REPLAY          0x88    /* set: the next Script_VMStep executes END (0xFFFF) */

#define GE_RUN_PENDING_PC  14      /* game event 14: NpcAi_DispatchPendingEventOrFinalize */
#define NO_EVENT_PC        33060   /* the engine's "no scene" pc */

/* Kick-off sites: E8 NpcAi_StepScriptActionStateMachine(vm, 0) right after vm->state = 4. */
static const uint32_t k_kickSites[] = {
    0x1EEFAF,  /* Npc_TickScriptActionDispatch: type 7 MapLeaveScene (game event 25) */
    0x1F211B,  /* NpcAi_BeginScriptedEventFromRequestDescriptor (game event 1) */
    0x1F2DBB,  /* Scene_TickDispatchType6NpcEvent: type 6 MapEnterScene (game event 24) */
    0x1F32BD,  /* NpcAi_OnPostCutsceneFade_DispatchFollowupEvent (game event 28; warp arrival type 15) */
    0x1F372D,  /* NpcAi_CheckAndDispatchStoryEventByChapter (game event 31; story banks) */
    0x1F3950,  /* OnRevival_DispatchNpcReactionAndTeleportCompanions (game event 3; type 16) */
    0x1F512D,  /* NpcAi_DispatchPendingEventOrFinalize (game event 14; walk-in boxes, "play scene now") */
    0x1F6186,  /* NpcAi_StartEventScriptAtPc with step_now = 1 (every caller below that passes 1) */
    0x1F7541,  /* NpcAi_TriggerScriptedEventKind58_ForceVolkanonReact (game event 19) */
};
/* Every E8 NpcAi_StartEventScriptAtPc (all 28 in the exe). Callers passing step_now = 0 start the
 * scene unstepped; the wrapper gates it after the call. Those passing 1 are gated at +0x1F6186. */
static const uint32_t k_startSites[] = {
    0x1F05F6, 0x1F08E2,             /* NpcAi_PerFrameTick (0x1F05F6: map bank, step 0) */
    0x1F1C7F, 0x1F1F82,             /* NpcAi_OnReceivedThrownItem_... (game event 5; step 0) */
    0x1F23C0,                       /* game event 2: companion leaves party */
    0x1F26CD,                       /* NpcAi_AdvanceQuestProgressAndScheduleReaction (step 0) */
    0x1F2873,                       /* GameEvent_RunSoilInspectScene (step 0) */
    0x1F2927, 0x1F2A45, 0x1F2B16, 0x1F2BE8,   /* game events 17, 20 (town-event map scene), 22, 23 */
    0x1F2ED2,                       /* NpcAi_TickEventPriorityCascade (game event 26; step 0) */
    0x1F30B4,                       /* NpcAi_TickEventMovementOrFinalize (game event 27; step 0) */
    0x1F33A4, 0x1F3417, 0x1F34D6, 0x1F3570, 0x1F37C6,   /* game events 28, 29, 21, 30, 32 */
    0x1F3B5D,                       /* Fishing_ProcessCatch (step 0) */
    0x1F3D53,                       /* game event 12: DailyMorningReset */
    0x1F6BE4,                       /* NpcAi_TickOne (game event 4: talking; step_now from the resolver) */
    0x1F6CD7,                       /* Player_OnEatFood_... (step 0) */
    0x1F702E, 0x1F7143, 0x1F7250, 0x1F735E, 0x1F73DE, 0x1F744F,   /* game events 7..11, 18 */
};
#define N_KICK  ((int)(sizeof k_kickSites / sizeof k_kickSites[0]))
#define N_START ((int)(sizeof k_startSites / sizeof k_startSites[0]))

typedef char (__fastcall *StepFn)(uint8_t *vm, unsigned int delta);
typedef char (__fastcall *StartFn)(uint8_t *ctx, int slot, unsigned int pc, int stepNow);
typedef char (__fastcall *LoadBankFn)(uint8_t *slot, unsigned int bank);
typedef char (__fastcall *ReadFieldFn)(int *out, char sel, int bit, int width);
typedef void *(__fastcall *ToastFn)(void *parent, char altVtbl, float x, float y, int color,
                                    const char *msg, int p7, int numA, int numB);

/* ------------------------------------------------------------------ tuning */

#define EV_TIMEOUT       180      /* frames without a reply: run the scene anyway (fail open, logged) */
#define RELEASE_DELAY    12       /* frames between the scene's end and the release (> the 6-frame delta period) */
#define GRANT_DELAY      10       /* host: delay a grant this long when another player just released the key */
#define RECENT_RELEASE   120      /* ... "just" = within this many frames */
#define NOTE_AFTER       60       /* host: a token held this long is announced to the others */
#define DEFER_RETRY      60       /* a deferred map scene asks again this often */
#define DEFER_GIVEUP     (60 * 600) /* ... for at most 10 min while another player holds it */
#define DEF_MAX          4        /* deferred map scenes waiting at once (a refused type 6 and type 15 of one arrival) */
#define ONE_MAX          4        /* kept one-shot game events */
#define ONE_RETRY        60       /* a kept one-shot event asks for its token again this often */
#define ONE_AGE          (60 * 600) /* ... and is dropped 10 min after it was first lost */
#define HOLD_RETRY       60       /* a parked scene whose trigger used something up asks again this often */
#define HOLD_MAX         (60 * 600) /* ... and runs anyway after 10 min (never ended unrun: its item is gone) */
#define CHAIN_POLL       30       /* host: REG_SUBEV_NOW is looked at this often */
#define CHAIN_RECENT     1800     /* host: a release this recent names the town event's starter */
#define CHAIN_NOTE       600      /* host: the owner note is sent again this often (late joiners) */
#define PAY_WINDOW       3600     /* host: an every-PC scene's op paid within this window is not paid again */
#define PAY_WAIT         180      /* a PC waits this long for the host's pay-once answer, then pays (fail open) */
#define GRANT_UNUSED     120      /* a deferred grant whose scene never started is handed back */
#define PARK_WAIT        0x7FFFFFF0u
#define TOAST_GAP        300

#define MAX_HELD   16
#define MAX_RUN    4
#define MAX_TOK    24

enum { POL_NONE = 0, POL_REFUSE = 1, POL_DEFER = 2 };
enum { V_RUN, V_PARK, V_DENY };
enum { AQ_WAIT, AQ_GRANTED, AQ_DENIED };
enum { RQ_IDLE, RQ_WAIT, RQ_DONE };

typedef struct {
    uint32_t id, key;
    int      policy, hostOnly, box;   /* box: a type 3 walk-in box scene */
    int      lobby;                   /* an NPC scene whose only gated op is 559 (Volkanon's festival talk) */
    int      leave;                   /* a type 7 MapLeaveScene whose only action op is 443 SetFlagBit */
    int      morning;                 /* a type 62 SubEventMorningScene: runs on the town event's owner (else the host) */
    int      consume;                 /* gated primary scene of type 4 / 38 / 50: game event 5 used the item up first */
    int      every;                   /* map-bank defeat / area-cleared scene: runs on every PC, pays once */
    int      qdone;                   /* a request's turn-in (request banks 144..210, op 525 / 458, no op 530) */
    int      kind, bank, pc;
    const char *why;
} EvClass;

/* a one-shot game event whose scene could not run here (kept, queued again later) */
typedef struct {
    int      used, kind;              /* game event kind 18 / 26 / 27 / 28 */
    uint64_t ev;                      /* its 8-byte queue entry */
    uint8_t  c56, c57; uint16_t c66;  /* kind 28: the scene context's follow-up state (CTX_POST_*, CTX_PREV_EVENT) */
    uint32_t key; int holder;         /* the token its scene needs; who had it */
    int      chapter, room;           /* REG_MAIN_SCENARIO and the room when it was lost */
    uint32_t first, next, grantAt;
    int      granted, tries;
} OneKept;

/* ------------------------------------------------------------------ state */

static int      s_installed, s_toastOn = 1, s_trace;
static int      s_scriptAudit;
static uint32_t s_lastToast;
static StepFn     s_origStep;
static StartFn    s_origStart;

/* this PC */
static struct { uint32_t key; uint32_t relAt; int used; } s_held[MAX_HELD];
static struct { uint8_t *vm; uint32_t key; int used; } s_run[MAX_RUN];
static struct { int state; uint8_t seq; uint32_t key, id; uint8_t granted, holder; uint32_t t; } s_req;
/* a parked scene. hold: its trigger used something up, so a refusal keeps it parked (asked again every
 * HOLD_RETRY frames from holdSince on) instead of ending it. one: the one-shot game event that started it. */
static struct { int on; uint8_t *vm; uint8_t *slot; uint32_t pc; EvClass c; uint32_t t; int hold, holder; uint32_t holdSince, next; OneKept one; } s_park;
typedef struct { int on; EvClass c; int room; uint32_t t, next, grantAt; int granted, bossIntro; } DefScene;
static DefScene s_def[DEF_MAX];
static uint32_t s_deferredBossRestart;
static OneKept  s_one[ONE_MAX];
/* the running town event's owner (DESIGN.md section 13, "Town events belong to their starter").
 * s_chain: the host's table; s_chainView: what this PC was told (on the host the same). */
static struct { int bank, owner; uint32_t pollAt, noteAt; } s_chain;
static struct { int bank, owner; } s_chainView;
static struct { int due; uint32_t at; } s_morning;   /* a guest owner's type 62 morning step to queue */
static struct { const void *vm; const uint8_t *slot; int kind, bank, pc; } s_started;   /* the last scene start */
static struct { uint8_t *vm; uint32_t id; } s_every;   /* the every-PC (defeat / area-cleared) scene running here */
static uint8_t  s_busyMask;      /* players noted busy (from notes / the host's table) */
static uint32_t s_busySince[4];  /* when each player's busy bit came up (events_save_allowed) */
static void tick_busy_since(void);
/* boss rooms (v4): a late joiner's intro scene runs without its cutscene part */
static struct { int on, noBossSpawn, openBarrier; uint8_t *vm; uint32_t id; uint32_t pc, pcAt, kicks, companionWaitAt; } s_skip;
static int s_skipBarrierOpen, s_skipBarrierWasSet;
static void skip_barrier_open(void);
static void skip_barrier_restore(void);
static void write_flag(int bit, int width, int value);
static struct { int on; uint8_t *vm; EvClass c; } s_bossRun;   /* a boss intro running in full here */
static void story_note(int busy);
static struct { int on; uint8_t *vm; uint8_t *slot; uint32_t pc; EvClass c; uint32_t t; } s_bhold;
static int      s_skipTest;      /* RF4MP_TEST_INTRO_SKIP=1: every map-entry scene that spawns event actors runs skipped */
#define BHOLD_MAX 120            /* frames a boss-room intro waits for monsters.c to know whether a fight runs */

/* festival lobby (DESIGN.md section 13, "Festival contests together") */
enum { FS_IDLE, FS_WAIT, FS_RUN };
static struct {
    int      state;
    uint8_t *armVm; int armBank;          /* a Volkanon scene started here (gate): its op 559 joins the lobby */
    uint8_t *vm; int bank;                /* FS_WAIT: the scene held at op 559 */
    uint32_t t, toastAt, overSince, aloneSince;   /* aloneSince: FS_WAIT without a synced session since */
    int      go, refused, holder, seen, lost;
    uint8_t  joined, need, secs; uint16_t room; int first; uint32_t noteAt;   /* the last FES_LOBBY note */
} s_fes;
static int  s_fesOk;                      /* op 559's slot is ours: the lobby is on */
static void fes_on_note(int op, int player, uint32_t id);
enum { LB_IDLE, LB_OPEN, LB_RUN };
/* host only: the lobby. joined = players held at op 559, need = players on the lobby's room, run = started */
static struct { int state; uint16_t room; int festa; uint8_t joined, need, run; uint32_t openedAt, runAt, noteAt; } s_lob;

/* host only */
static struct { uint32_t key, id; int owner; uint32_t since; int noted; int relBy; uint32_t relAt; int used; } s_tok[MAX_TOK];
static struct { int peer; MsgEventReply r; uint32_t at; int used; } s_replies[8];

/* test knobs (RF4MP_EVENTTEST="busy=story|subev|scene|all|0xKEY,frames=900,delay=20,trace=1") */
#define TB_STORY 1
#define TB_SUBEV 2
#define TB_SCENE 4
#define TB_FESTA 8                       /* busy=festlobby: player 4 stands on the festival lobby's map and never joins */
static int      s_testBusy;              /* TB_* mask */
static uint32_t s_testKey;               /* busy=0x... : this exact key */
static uint32_t s_testFrames, s_testDelay, s_testStart;
static int      s_testArmed;
static struct { uint8_t seq; uint32_t key; uint8_t granted, holder; uint32_t at; int used; } s_selfReply;

/* ------------------------------------------------------------------ helpers */

static uint32_t now(void) { return mp_tick(); }
static int      elapsed(uint32_t since, uint32_t n) { return (uint32_t)(now() - since) >= n; }
static int      due(uint32_t at) { return (int32_t)(now() - at) >= 0; }
static int      test_on(void) { return (s_testBusy || s_testKey) && mp_is_host(); }
static int      others(void) { return mp_session_running() || test_on(); }
static uint8_t *ctx_block(void) { return (uint8_t *)RF4(RVA_g_currentSceneContext); }
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static int32_t  rd32(const uint8_t *p) { return (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24)); }
static uint32_t vm_state(const uint8_t *vm) { return *(const uint32_t *)(vm + VM_STATE); }

void events_toast_fallback(const char *utf8)
{
    void *parent = RF4V(void *, RVA_g_gameMainTask);
    if (!parent || !utf8) return;
    /* same arguments as the game's own call in rf4ShipmentReport_Tick (locks.c uses them too) */
    ((ToastFn)RF4(RVA_Toast_SpawnInstantMessage))(parent, 1, 0.0f, 64.0f, 0, utf8, 0, 0, 0);
}

static void toast(const char *msg)
{
    mp_log("events: %s", msg);
    if (!s_toastOn || (s_lastToast && !elapsed(s_lastToast, TOAST_GAP))) return;
    s_lastToast = now() | 1;
    hud_toast(msg);
}

static void toast_busy(int player)
{
    char b[64];
    if (player < 0 || player > 3) snprintf(b, sizeof b, "Someone else is in an event.");
    else snprintf(b, sizeof b, "Player %d is in an event.", player + 1);
    toast(b);
}

static const char *key_name(uint32_t key, char *buf, int n)
{
    if (key == EVK_STORY) snprintf(buf, n, "story");
    else if (key == EVK_FESTIVAL) snprintf(buf, n, "festival contest");
    else if ((key & 0xF0000000u) == 0x60000000u) snprintf(buf, n, "town event bank %u", key & 0xFFF);
    else snprintf(buf, n, "scene %s bank %u pc 0x%04X",
                  (key >> 28) == 0 ? "global" : (key >> 28) == 1 ? "primary" : "map",
                  (key >> 16) & 0xFFF, key & 0xFFFF);
    return buf;
}

/* ------------------------------------------------------------------ classification */

/* Is `pc` registered under entry type `type` in this bank? maxKey = the largest key value of the
 * matching entry (-1 when it has no keys). Same walk as Npc_FindNextActionEntryOfType (+0x23DE30):
 * u16 count at 4*type, u16 list offset at 4*type+2, entries {u16 n; u16 pc; n x {u8 tag; i32}}. */
static int bank_has(const uint8_t *slot, int type, uint32_t pc, int32_t *maxKey)
{
    const uint8_t *buf = *(uint8_t *const *)(slot + SLOT_BUF), *scene = *(uint8_t *const *)(slot + SLOT_SCENE);
    uint32_t size = *(const uint32_t *)(slot + SLOT_SIZE), count, i, k;
    uint16_t list, p = 0;
    if (!buf || !scene || !slot[SLOT_LOADED] || (uint32_t)type >= *(const uint32_t *)(scene + SCENE_TYPE_SLOTS)) return 0;
    if (4u * type + 4 > size) return 0;
    count = rd16(buf + 4 * type);
    list = rd16(buf + 4 * type + 2);
    for (i = 0; i < count; i++) {
        uint32_t at = (uint16_t)(list + p), n;
        if (at + 4 > size) return 0;
        n = rd16(buf + at);
        if (rd16(buf + at + 2) == pc) {
            int32_t m = -1;
            for (k = 0; k < n && at + 4 + 5 * k + 5 <= size; k++) {
                int32_t v = rd32(buf + at + 4 + 5 * k + 1);
                if (v > m) m = v;
            }
            if (maxKey) *maxKey = m;
            return 1;
        }
        p = (uint16_t)(p + 5 * n + 4);
    }
    return 0;
}

/* ---- what a scene can do: a flow-follow over its bytecode (Script_VMStep's layouts, docs/18 §4) */

#define SC_SUBEV    1   /* op 536 StartReservedSubEvent / 549 FinishCurrentSubEvent */
#define SC_FESTIVAL 2   /* op 559 StartFestivalContest */
#define SC_REWARD   4   /* items to the player: 423/424 GivePlayerItem, 457/459 reward popups,
                           460 AddRewardItem, 462 GiveRewardItems, 675 ConvertMedalsToGold */
#define SC_SPAWN    8   /* op 153/154/155 SpawnEventActor(Variant/Ex): a boss room's intro spawns its boss */
#define SC_FESRANK  0x10 /* op 569 RankFestivalContestants: a festival's results (map bank 48: the judged contests'
                            warp-arrival results, event 3700, and the arena contests' type 25 results) */
#define SC_SETFLAG  0x20 /* op 443 SetFlagBit (Script_VMOp_SetGameFlagBitDirect +0x20AEE0) */
#define SC_OTHEROP  0x40 /* any other action op */
#define SC_OPS      (SC_SETFLAG | SC_OTHEROP)   /* what scene_ops() reports; scene_flags() leaves them out */
#define SC_HAND     0x100 /* op 208 / 209 HandOrDropItem with the player (a constant 0) as the holder: an item into
                             this PC's bag (Script_Action_HandOrDropItem +0x1FF420), like the reward ops */
#define SC_QDONE    0x200 /* op 525 CompleteQuest / 458 ShowQuestReward: a request's turn-in */
#define SC_QACCEPT  0x400 /* op 530 CommitQuestAcceptance: a request's offer */
#define SC_BOSS     0x800 /* a boss fight's setup: op 153/154/155 SpawnEventActor of a constant character 200..253
                             (arg 0, Script_VMOp_SpawnEventActor +0x213660 reads it from stack[n-3]), or op 443
                             SetFlagBit(99, non-zero), the arena barrier (zone-2 flag 99). Every boss room's entry
                             scene has one of the two; the clinic's warp arrival (map bank 132, Search actors 269
                             only) has neither and was taken for a boss intro (2026-10-29) */
#define SC_INCOMPLETE 0x1000 /* reachable bytecode could not be fully followed */
#define SC_UNSAFE   0x2000 /* an action op outside k_harmlessOps, or an EVAL (it may assign): the scene changes state */

/* Script ops that only show or move things (309 of them, picked from tools/modding refdata/opcode_table.json by
 * category, 2026-10-30): dialogue (text, speakers, portraits, boxes, choices; not the friendship / flag / item
 * ones, nor 319 / 320 nicknames), waits, the camera, fades and tints, music and sounds, reads (queries without
 * dice or caches; EvalCondScript), and moving, turning, animating, freezing or warping (same map) the player and
 * characters (85..152, 174, 185, 211, 250..254, 286, 393..395, 665), and 332 WarpToMap (this PC's player only). Excluded besides: 377 / 378, 524, 555 / 556,
 * 569, 698. A scene whose reachable code holds only these and no EVAL changes nothing another PC would see, so
 * it runs on every PC that triggers it, without the event lock: a "you can't go there yet" scene was refused on
 * a PC while another player held the lock, and that player walked past the block (2026-10-30). */
static const uint8_t k_harmlessOps[128] = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xBF, 0xFE, 0xAF, 0xCE, 0xAA, 0xAA,
    0xAA, 0xE3, 0x23, 0xC1, 0x00, 0x40, 0x40, 0xFE, 0xFE, 0x0E, 0x28, 0x00, 0x1C, 0x39, 0xAB, 0xD4,
    0x56, 0x32, 0x07, 0x4D, 0x01, 0x00, 0x60, 0x00, 0x12, 0xD2, 0x4F, 0x45, 0x55, 0xE9, 0x19, 0xF8,
    0xFF, 0xCF, 0xD8, 0xB9, 0x15, 0x00, 0x03, 0x87, 0x00, 0x20, 0x40, 0x00, 0x86, 0x2C, 0x00, 0x03,
    0x00, 0x40, 0x60, 0x00, 0x40, 0x00, 0xA2, 0xA1, 0xE3, 0x07, 0x01, 0x00, 0xDD, 0xC0, 0x41, 0xD8,
    0xD2, 0x17, 0x04, 0x52, 0x17, 0x40, 0xE0, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
/* An EVAL statement's expression (u16 offset at +2) that touches no game variable: only the scene's registers
 * (reg0..reg9), literals and operators, e.g. "reg1 += 12". A packed variable (0x02) or a variable array (0x06)
 * may be a game flag it assigns: then the scene changes state. Token layouts as Script_EvalExpressionOrVar
 * (+0x23EA10) reads them (a single-leaf form 3 / 4 / 5 / 0x11..0x13 assigns nothing). */
static int eval_local(const uint8_t *buf, uint32_t size, uint32_t off)
{
    int n = 0;
    if (off >= size) return 0;
    if (buf[off] == 3 || buf[off] == 4 || buf[off] == 5 || (buf[off] >= 0x11 && buf[off] <= 0x13)) return 1;
    while (off < size && n++ < 64) {
        uint8_t t = buf[off];
        if (t == 0x00) return 1;                                   /* END */
        if (t == 0x01) off += 5;                                   /* i32 literal */
        else if (t >= 0x07 && t <= 0x10) off += 1;                 /* reg0..reg9 */
        else if (t >= 0x14 && t <= 0x16) off += 1;                 /* 0 / -1 / 1 */
        else if (t == 0x17 || t == 0x18) off += 2;
        else if (t == 0x19 || t == 0x1A) off += 3;
        else if (t >= 0x80) off += 1;                              /* operator */
        else return 0;                                             /* a variable, or a token not known here */
    }
    return 0;
}
static int harmless_op(uint32_t op) { return op < 1024 && (k_harmlessOps[op >> 3] >> (op & 7) & 1); }
#define SC_DONE     0x8000
#define SCAN_MAX_STMTS 4096
#define SCAN_STACK     96
#define SCAN_CACHE     512

static uint8_t s_seen[0x10000 / 8];
/* keyed on the scene and on the bank's buffer and size: a bank reloaded into the running game (the modkit's hot
 * reload) gets a new buffer or size and is scanned again; a same-size edit in place is caught by the whole cache
 * being dropped every SCAN_CACHE_LIFE frames (events_tick) */
static struct { uint32_t id; uint16_t flags; const uint8_t *buf; uint32_t size; } s_scanCache[SCAN_CACHE];
#define SCAN_CACHE_LIFE 600
static uint32_t s_auditSeen[256];

/* An action argument (a u16 offset of an expression in the bank) that is the constant 0: the leaf forms of
 * Script_EvalExpressionOrVar (+0x23EA10: tag 3 / 4 typed constant, tag 5 u16, 0x12 "0") and the one-token
 * postfix streams (0x14 / 0x17 / 0x18 / 0x19 / 0x1A / 0x01 pushes, then END 0x00). actor(player) = tag3(0). */
static int expr_const(const uint8_t *buf, uint32_t size, uint32_t off, int32_t *v)
{
    if (off >= size) return 0;
    switch (buf[off]) {
    case 0x03: case 0x04: if (off + 5 > size) return 0; *v = (int32_t)rd32(buf + off + 1); return 1;
    case 0x05: if (off + 3 > size) return 0; *v = rd16(buf + off + 1); return 1;
    case 0x12: *v = 0; return 1;
    case 0x14: case 0x15: case 0x16: if (off + 2 > size || buf[off + 1]) return 0; *v = buf[off] == 0x14 ? 0 : buf[off] == 0x15 ? -1 : 1; return 1;
    case 0x17: if (off + 3 > size || buf[off + 2]) return 0; *v = buf[off + 1]; return 1;
    case 0x18: if (off + 3 > size || buf[off + 2]) return 0; *v = (int8_t)buf[off + 1]; return 1;
    case 0x19: if (off + 4 > size || buf[off + 3]) return 0; *v = rd16(buf + off + 1); return 1;
    case 0x1A: if (off + 4 > size || buf[off + 3]) return 0; *v = (int16_t)rd16(buf + off + 1); return 1;
    case 0x01: if (off + 6 > size || buf[off + 5]) return 0; *v = (int32_t)rd32(buf + off + 1); return 1;
    }
    return 0;
}

static int expr_is_zero(const uint8_t *buf, uint32_t size, uint32_t off)
{
    if (off >= size) return 0;
    switch (buf[off]) {
    case 0x03: case 0x04: return off + 5 <= size && rd32(buf + off + 1) == 0;
    case 0x05: return off + 3 <= size && rd16(buf + off + 1) == 0;
    case 0x12: return 1;
    case 0x14: return off + 2 <= size && buf[off + 1] == 0;
    case 0x17: case 0x18: return off + 3 <= size && buf[off + 1] == 0 && buf[off + 2] == 0;
    case 0x19: case 0x1A: return off + 4 <= size && rd16(buf + off + 1) == 0 && buf[off + 3] == 0;
    case 0x01: return off + 6 <= size && rd32(buf + off + 1) == 0 && buf[off + 5] == 0;
    }
    return 0;
}

static int scan_scene(const uint8_t *buf, uint32_t size, uint32_t entry)
{
    uint16_t stack[SCAN_STACK];
    int sp = 0, n = 0, flags = 0;
    if (!buf || entry >= size) return SC_INCOMPLETE;
    memset(s_seen, 0, sizeof s_seen);
    stack[sp++] = (uint16_t)entry;
    while (sp > 0 && n < SCAN_MAX_STMTS) {
        uint32_t pc = stack[--sp];
        for (;;) {
            uint32_t op, k, cnt;
            if (pc + 2 > size || pc >= sizeof s_seen * 8u) { flags |= SC_INCOMPLETE; break; }
            if (s_seen[pc >> 3] & (1u << (pc & 7))) break;
            s_seen[pc >> 3] |= (uint8_t)(1u << (pc & 7));
            if (++n >= SCAN_MAX_STMTS) break;
            op = rd16(buf + pc);
#define PUSH(t) do { if ((uint32_t)(t) >= size || sp >= SCAN_STACK) flags |= SC_INCOMPLETE; else stack[sp++] = (uint16_t)(t); } while (0)
            if (op < 0xFFF0) {                                   /* action: op, argc, argc x u16 */
                if (pc + 4 > size || (uint64_t)pc + 2ull * (rd16(buf + pc + 2) + 2ull) > size) { flags |= SC_INCOMPLETE; break; }
                if (op == 536 || op == 549) flags |= SC_SUBEV;
                else if (op == 559) flags |= SC_FESTIVAL;
                else if (op == 423 || op == 424 || op == 457 || op == 459 || op == 460 || op == 462 || op == 675)
                    flags |= SC_REWARD;
                else if (op >= 153 && op <= 155) {
                    int32_t chr;
                    flags |= SC_SPAWN;
                    if (rd16(buf + pc + 2) >= 1 && expr_const(buf, size, rd16(buf + pc + 4), &chr) && chr >= 200 && chr <= 253)
                        flags |= SC_BOSS;
                }
                else if (op == 569) flags |= SC_FESRANK;
                else if ((op == 208 || op == 209) && rd16(buf + pc + 2) >= 1 && pc + 6 <= size
                         && expr_is_zero(buf, size, rd16(buf + pc + 4)))
                    flags |= SC_HAND;
                else if (op == 525 || op == 458) flags |= SC_QDONE;
                else if (op == 530) flags |= SC_QACCEPT;
                if (op == 443 && rd16(buf + pc + 2) >= 2) {
                    int32_t id, val;
                    if (expr_const(buf, size, rd16(buf + pc + 4), &id) && id == 99
                        && (!expr_const(buf, size, rd16(buf + pc + 6), &val) || val)) flags |= SC_BOSS;
                }
                if (!harmless_op(op)) flags |= SC_UNSAFE;
                flags |= op == 443 ? SC_SETFLAG : SC_OTHEROP;
                pc += 2 * (rd16(buf + pc + 2) + 2);
                continue;
            }
            if (pc + 4 > size && op != 0xFFFF) { flags |= SC_INCOMPLETE; break; }
            switch (op) {
            case 0xFFFF: goto next;                              /* RET */
            case 0xFFFB: if (!eval_local(buf, size, rd16(buf + pc + 2))) flags |= SC_UNSAFE; pc += 4; continue;   /* EVAL */
            case 0xFFF1: case 0xFFFD: pc += 4; continue;                    /* FRAME, RET_NZ */
            case 0xFFFC: pc += 6; continue;                      /* DIALOG */
            case 0xFFFE: PUSH(rd16(buf + pc + 2)); pc += 4; continue;   /* CALL: target, then back here */
            case 0xFFFA: pc = rd16(buf + pc + 2); continue;      /* JMP */
            case 0xFFF8: case 0xFFF9:                            /* BR_Z / BR_NZ: expr@+2 target@+4 */
                if (pc + 6 > size) { flags |= SC_INCOMPLETE; goto next; }
                PUSH(rd16(buf + pc + 4)); pc += 6; continue;
            case 0xFFF6: case 0xFFF7:                            /* SWITCH(_CLAMP): expr, n, n targets */
                if (pc + 6 > size) { flags |= SC_INCOMPLETE; goto next; }
                cnt = rd16(buf + pc + 4);
                for (k = 0; k < cnt && pc + 6 + 2 * k + 2 <= size; k++) PUSH(rd16(buf + pc + 6 + 2 * k));
                if (op == 0xFFF6) goto next;
                pc += 2 * (cnt + 3); continue;
            case 0xFFF3: case 0xFFF2: case 0xFFF5:               /* JMP_RAND, JMP_WEIGHTED, PROMPT_CHOICE_FORCED */
                cnt = rd16(buf + pc + 2);
                for (k = 0; k < cnt && pc + 4 + 2 * k + 2 <= size; k++) PUSH(rd16(buf + pc + 4 + 2 * k));
                goto next;
            case 0xFFF4:                                         /* PROMPT_CHOICE: n + 1 targets */
                cnt = rd16(buf + pc + 2) + 1;
                for (k = 0; k < cnt && pc + 4 + 2 * k + 2 <= size; k++) PUSH(rd16(buf + pc + 4 + 2 * k));
                goto next;
            default: flags |= SC_INCOMPLETE; goto next;          /* unknown VM instruction */
            }
#undef PUSH
        }
    next:;
    }
    if (sp > 0 || n >= SCAN_MAX_STMTS) flags |= SC_INCOMPLETE;
    return flags;
}

static int scene_scan_cached(const uint8_t *slot, uint32_t id, uint32_t pc)
{
    uint32_t h = (id * 2654435761u) >> 23;   /* 9 bits */
    const uint8_t *buf = *(uint8_t *const *)(slot + SLOT_BUF);
    uint32_t size = *(const uint32_t *)(slot + SLOT_SIZE);
    int f;
    if (s_scanCache[h].id == id && (s_scanCache[h].flags & SC_DONE) && s_scanCache[h].buf == buf && s_scanCache[h].size == size)
        return s_scanCache[h].flags & ~SC_DONE;
    f = scan_scene(buf, size, pc);
    s_scanCache[h].id = id;
    s_scanCache[h].flags = (uint16_t)(f | SC_DONE);
    s_scanCache[h].buf = buf;
    s_scanCache[h].size = size;
    return f;
}
static int scene_flags(const uint8_t *slot, uint32_t id, uint32_t pc) { return scene_scan_cached(slot, id, pc) & ~SC_OPS; }
static int scene_ops(const uint8_t *slot, uint32_t id, uint32_t pc)   { return scene_scan_cached(slot, id, pc) & SC_OPS; }

/* Opt-in diagnostics for script authors. Reports each scene identity once, with the traits the
 * multiplayer layer actually recognizes and whether its bytecode walker hit an unknown/invalid path. */
static void audit_scene(const uint8_t *slot, const EvClass *c)
{
    uint32_t h;
    int f;
    char traits[128], rule[32];
    size_t n = 0;
    if (!s_scriptAudit || !c) return;
    h = (c->id * 2654435761u) >> 24;
    if (s_auditSeen[h] == c->id + 1u) return;
    s_auditSeen[h] = c->id + 1u;
    if (!slot || !slot[SLOT_LOADED]) { mp_log("script audit: scene %08X could not be scanned (bank slot unavailable)", c->id); return; }
    f = scene_scan_cached(slot, c->id, (uint32_t)c->pc);
    traits[0] = 0;
#define TRAIT(bit, label) do { if (f & (bit)) { n += (size_t)snprintf(traits + n, sizeof traits - n, "%s%s", n ? "," : "", label); } } while (0)
    TRAIT(SC_SPAWN, "event-actor-spawn");
    TRAIT(SC_BOSS, "boss-setup");
    TRAIT(SC_REWARD, "item-reward");
    TRAIT(SC_HAND, "item-hand-off");
    TRAIT(SC_SETFLAG, "flag-write");
    TRAIT(SC_QDONE, "quest-completion");
    TRAIT(SC_QACCEPT, "quest-acceptance");
    TRAIT(SC_SUBEV, "town-event-state");
    TRAIT(SC_FESTIVAL | SC_FESRANK, "festival");
#undef TRAIT
    if (!n) snprintf(traits, sizeof traits, "no-recognized-effects");
    if (c->kind == 1 && c->bank >= 211 && c->bank <= 224) snprintf(rule, sizeof rule, "story-bank-range");
    else if (c->kind == 1 && c->bank >= 48 && c->bank <= 210) snprintf(rule, sizeof rule, "event-bank-range");
    else if (c->kind == 1) snprintf(rule, sizeof rule, "other-primary-bank");
    else snprintf(rule, sizeof rule, "scene-identity");
    mp_log("script audit: scene %08X kind=%d bank=%d pc=%04X policy=%s rule=%s traits=%s scan=%s",
           c->id, c->kind, c->bank, c->pc, c->why, rule, traits,
           (f & SC_INCOMPLETE) ? "INCOMPLETE-review bytecode" : "complete-known opcodes");
}

/* ---- a request turned in twice (2026-10-21: a crash, then a wrong reward)
 * The request banks 144..210 hold each request's offer (CommitQuestAcceptance, op 530) and its turn-in (type 27
 * talk / type 38 hand-in: ShowQuestReward op 458, CompleteQuest op 525); every op 525 of rf3.mc is in them. One
 * request is active at a time: g_npcQuestFlags (+0xE9AC64) +6 bit 1 (bit 49), set at acceptance, cleared by
 * the completion, in the shared region `requests`. The turn-in's talk is offered from the villager's own
 * state, so a second player could turn in a request the first had already completed: op 458
 * (Script_VMOp_SpawnNpcQuestRewardPopup +0x20E610) then read a NULL record (+0x20E6C6, a crash; requests.c
 * guards it since 57c1945) or, with its record pointer cached in the scene context (+0x88), the cleared record
 * (a wrong reward: a cabbage), and op 525 counted the clear, the prince points and the friendship again. With
 * other players in the world, a turn-in scene (op 525 / 458 reachable, no op 530) is refused at its start, and
 * again when its token arrives, while the bit is clear: "Another player already completed this request." */
#define REQ_BANK_FIRST       144
#define RVA_g_npcQuestFlags  0xE9AC64
#define QUEST_ACTIVE_BYTE    6
#define QUEST_ACTIVE_BIT     0x02
static int request_active(void) { return (RF4V(uint8_t, RVA_g_npcQuestFlags + QUEST_ACTIVE_BYTE) & QUEST_ACTIVE_BIT) != 0; }

static int read_flag(int bit, int width)
{
    int v = 0;
    if (!RF4V(void *, RVA_g_gameFlagsBuffer)) return 0;
    if (!((ReadFieldFn)RF4(RVA_GameFlags_ReadField))(&v, 0, bit, width)) return 0;
    return v;
}

/* The rule (DESIGN.md section 3). Returns 0 for an ungated scene. */
static int classify(const uint8_t *vm, EvClass *c)
{
    const uint8_t *slot = *(uint8_t *const *)(vm + VM_BANK);
    int32_t mk;
    memset(c, 0, sizeof *c);
    if (!slot || !slot[SLOT_LOADED]) return 0;
    c->kind = *(const int32_t *)(slot + SLOT_KIND);
    c->bank = *(const int32_t *)(slot + SLOT_INDEX);
    c->pc   = (int)(*(const uint32_t *)(vm + VM_PC) & 0xFFFF);
    c->id   = EV_SCENE_ID(c->kind, c->bank, c->pc);
    c->why  = "ungated";
    if (c->pc == NO_EVENT_PC) return 0;
    if (c->kind == 1) {                                 /* primary bank */
        if (c->bank >= 211 && c->bank <= 224) {         /* story bank of a chapter (types 69..72) */
            c->key = EVK_STORY; c->policy = POL_REFUSE; c->why = "story bank";
        } else if (c->bank >= 48 && c->bank <= 210) {   /* town event / quest bank */
            c->key = EVK_SUBEV(c->bank); c->policy = POL_REFUSE; c->why = "town-event bank";
            if (c->bank >= REQ_BANK_FIRST && (scene_flags(slot, c->id, (uint32_t)c->pc) & (SC_QDONE | SC_QACCEPT)) == SC_QDONE) {
                c->qdone = 1; c->why = "request turn-in";
            }
            if (relations_hosts_town_event(c->bank)) { c->hostOnly = 1; c->why = "the host's marriage / family town event"; }
            else if (bank_has(slot, 62, (uint32_t)c->pc, NULL)) { c->morning = 1; c->why = "town-event morning scene"; }
        } else if (bank_has(slot, 50, (uint32_t)c->pc, NULL)) {   /* NPC bank: special thrown item (ring) */
            c->key = EVK_STORY; c->policy = POL_REFUSE; c->why = "special-item reaction";
        }
    } else if (c->kind == 2) {                          /* map bank */
        /* a map's leave scene (type 7, game event 25, kicked at +0x1EEFAF as the next map loads; the tail
         * slot still holds the bank of the map left, bank index = that room) that only resets flags: the
         * Rune Prana lever rooms M37/M39/M40/M43/M44/M59 clear their lever and seal-door flags (503/504 ...)
         * so the ambush is armed again on the next visit. Ungated; leave_step() holds its flag writes while
         * another player is still in that room (DESIGN.md section 5, Puzzle switches). */
        if (bank_has(slot, 7, (uint32_t)c->pc, NULL) && scene_ops(slot, c->id, (uint32_t)c->pc) == SC_SETFLAG) {
            c->leave = 1;
            c->why = "map leave scene (flag resets only)";
            return 0;
        }
        /* the judged contests' results (festivals 8..17): Volkanon's fishing talk at 17:00 and his crop / dish /
         * craft hand-in (bank 3 types 24 and 4) warp the player to map 48 with event 3700; this warp-arrival
         * scene (tail bank 48 pc 0x040E, the only type 15 scene with op 569) ranks the player's own entry
         * (REG_FES_WORK*, the staged item, the fish record: per PC) against rivals rolled here, writes this
         * PC's own placing registers and gives the prize into this PC's bag. Every entrant runs its own, as
         * each lobby contestant runs its own results. Gated per scene, a second entrant's arrival was
         * deferred until the first one's ceremony had ended. */
        if (bank_has(slot, 15, (uint32_t)c->pc, NULL)
            && (scene_flags(slot, c->id, (uint32_t)c->pc) & (SC_FESRANK | SC_FESTIVAL)) == SC_FESRANK) {
            c->why = "judged contest results (this player's own)";
            return 0;
        }
        if (bank_has(slot, 6, (uint32_t)c->pc, NULL))       { c->key = c->id; c->policy = POL_DEFER;  c->why = "map enter scene"; }
        else if (bank_has(slot, 15, (uint32_t)c->pc, NULL)) { c->key = c->id; c->policy = POL_DEFER;  c->why = "warp arrival scene"; }
        else if (bank_has(slot, 3, (uint32_t)c->pc, NULL))  { c->key = c->id; c->policy = POL_REFUSE; c->why = "walk-in box scene"; c->box = 1; }
        /* defeat / area-cleared scenes (types 17, 68, 2 with a key >= 1025) run on every PC: they open
         * this PC's barriers and doors, which a refused copy left closed (a guest's boss room stayed
         * shut after the kill, 2026-10-20); none of the 155 gives items, their flag writes are
         * bit-merged */
        else if (bank_has(slot, 17, (uint32_t)c->pc, NULL) || bank_has(slot, 68, (uint32_t)c->pc, NULL)
                 || (bank_has(slot, 2, (uint32_t)c->pc, &mk) && mk >= 1025)) {
            c->why = "defeat / cleared scene";
            c->every = 1;   /* its prince points and tourists are paid once (pay_op) */
            return 0;
        }
    }
    if (c->policy == POL_NONE && (c->kind == 1 || c->kind == 2)) {
        /* an NPC / map scene the bank rule lets through: look at what it does */
        int f = scene_flags(slot, c->id, (uint32_t)c->pc);
        if (f & SC_FESTIVAL) {
            c->key = EVK_FESTIVAL; c->policy = POL_REFUSE; c->why = "festival contest start";
            /* Volkanon's FestivalTalkDuring scenes (primary bank 3, type 24, festivals 1..7): no token at the
             * start, the festival lobby holds them at op 559 instead. The map-bank ones (trophy-room replays
             * in bank 70, the debug menus in 4 / 44) fade the screen before op 559 and keep the token. */
            c->lobby = s_fesOk && c->kind == 1 && (f & ~SC_HAND) == SC_FESTIVAL;
        }
        else if (f & SC_SUBEV) {
            int b = read_flag(GF_REG_SUBEV_NOW, 9);
            if (!b) b = read_flag(GF_REG_SUBEV_RSV, 9);
            c->key = b ? EVK_SUBEV(b) : c->id; c->policy = POL_REFUSE; c->why = "town-event start/finish";
        } else if (f & SC_REWARD) { c->key = c->id; c->policy = POL_REFUSE; c->why = "gives items"; }
        else if (f & SC_HAND) { c->key = c->id; c->policy = POL_REFUSE; c->why = "hands the player an item"; }
    }
    /* game event 5 (NpcAi_OnReceivedThrownItem_AdvanceProgressAndDispatchReaction +0x1F1730) takes the item from
     * the bag (Player_DecrementItemStackAfterUse) before it starts the reaction (start sites +0x1F1C7F /
     * +0x1F1F82, step 0): a gift (type 4), a hand-in (type 38 ItemReceiptReaction) or the ring (type 50) */
    if (c->policy != POL_NONE && c->kind == 1
        && (bank_has(slot, 4, (uint32_t)c->pc, NULL) || bank_has(slot, 38, (uint32_t)c->pc, NULL)
            || bank_has(slot, 50, (uint32_t)c->pc, NULL)))
        c->consume = 1;
    return c->policy != POL_NONE;
}

/* ------------------------------------------------------------------ host: the token table */

static void host_broadcast_note(int op, int player, uint32_t key, uint32_t id)
{
    int i;
    MsgEventNote m;
    m.type = M_EVENTNOTE; m.op = (uint8_t)op; m.player = (uint8_t)player; m.key = key; m.id = id;
    for (i = 1; i < 4; i++) if (i != player) mp_lock_send(i, &m, sizeof m);
    if (player != 0) {   /* the host's own player sees it too */
        if (op == EVN_BUSY) { s_busyMask |= (uint8_t)(1u << player); toast_busy(player); }
        else s_busyMask &= (uint8_t)~(1u << player);
        if (key == EVK_STORY) story_note(op == EVN_BUSY);
    }
}

static int test_holds(uint32_t key)
{
    if (s_testArmed != 1) return 0;
    if (s_testKey && key == s_testKey) return 1;
    if ((s_testBusy & TB_STORY) && (key == EVK_STORY || key == EVK_FESTIVAL)) return 1;
    if ((s_testBusy & TB_SUBEV) && (key & 0xF0000000u) == 0x60000000u) return 1;
    if ((s_testBusy & TB_SCENE) && (key >> 28) <= 2) return 1;
    return 0;
}

static int tok_find(uint32_t key, int create)
{
    int i, freeI = -1, oldI = -1;
    for (i = 0; i < MAX_TOK; i++) {
        if (s_tok[i].used && s_tok[i].key == key) return i;
        if (!s_tok[i].used) { if (freeI < 0) freeI = i; }
        else if (s_tok[i].owner < 0 && (oldI < 0 || (int32_t)(s_tok[i].relAt - s_tok[oldI].relAt) < 0)) oldI = i;
    }
    if (!create) return -1;
    if (freeI < 0) freeI = oldI;   /* reuse the longest-free entry */
    if (freeI < 0) return -1;
    memset(&s_tok[freeI], 0, sizeof s_tok[freeI]);
    s_tok[freeI].used = 1; s_tok[freeI].key = key; s_tok[freeI].owner = -1; s_tok[freeI].relBy = -1;
    return freeI;
}

/* Returns 1 = granted (owner = player), 0 = refused (*holder = owner). *delay: frames to hold the grant.
 * oneshot: the scene's trigger already used something up; the town event's owner does not refuse it. */
static int host_acquire(int player, uint32_t key, uint32_t id, int oneshot, int *holder, uint32_t *delay)
{
    int i;
    *holder = -1; *delay = 0;
    if (test_holds(key)) { *holder = 3; return 0; }
    /* a step of another player's running town event (DESIGN.md section 13, "Town events belong to their starter") */
    if (!oneshot && s_chain.bank && key == EVK_SUBEV(s_chain.bank) && s_chain.owner >= 0 && s_chain.owner != player) {
        *holder = s_chain.owner | EV_HOLDER_CHAIN;
        return 0;
    }
    if (key == EVK_FESTIVAL && s_lob.state != LB_IDLE) {   /* a replay or debug contest while the lobby's contest is on */
        uint8_t m = s_lob.state == LB_RUN ? s_lob.run : s_lob.joined;
        for (i = 0; i < 4 && !(m & (1u << i)); i++) {}
        *holder = i < 4 ? i : -1;
        return 0;
    }
    /* secgame: a guest holds at most what one PC can track (MAX_HELD): one sending made-up keys would fill
     * the table, and every later scene of everyone would run untracked (DESIGN.md section 21.2) */
    if (player > 0 && tok_find(key, 0) < 0) {
        int k, held = 0;
        for (k = 0; k < MAX_TOK; k++) if (s_tok[k].used && s_tok[k].owner == player) held++;
        if (held >= MAX_HELD) {
            NG_LOG_LIMITED("events: player %d already holds %d tokens; %08X refused", player + 1, held, key);
            return 0;
        }
    }
    if ((i = tok_find(key, 1)) < 0) { NG_LOG_LIMITED("events: token table full; %08X granted untracked", key); return 1; }
    if (s_tok[i].owner >= 0 && s_tok[i].owner != player) { *holder = s_tok[i].owner; return 0; }
    if (s_tok[i].owner < 0) {
        if (s_tok[i].relBy >= 0 && s_tok[i].relBy != player && !elapsed(s_tok[i].relAt, RECENT_RELEASE))
            *delay = GRANT_DELAY;   /* the last holder's deltas go out first */
        s_tok[i].owner = player; s_tok[i].since = now(); s_tok[i].noted = 0; s_tok[i].id = id;
    }
    return 1;
}

static void host_release(int player, uint32_t key)
{
    int i = tok_find(key, 0);
    if (i < 0 || s_tok[i].owner != player) return;
    if (s_tok[i].noted) host_broadcast_note(EVN_FREE, player, key, s_tok[i].id);
    s_tok[i].owner = -1; s_tok[i].relBy = player; s_tok[i].relAt = now(); s_tok[i].noted = 0;
}

/* ---- host: town events belong to their starter
 *
 * Op 536 StartReservedSubEvent (Script +0x2188D0) moves REG_SUBEV_RSV into REG_SUBEV_NOW (game-flag bits 153 /
 * 162, 9 bits) and op 549 FinishCurrentSubEvent (+0x218A40) clears NOW: a town event runs from one to the other,
 * over days, in steps (map scenes type 39 / 63..67, reactions type 27, the morning step type 62), each a scene of
 * its bank under EVK_SUBEV(bank). The token alone is released 12 frames after each step, so any player could
 * play the next step of an event another player started (29 banks recruit a villager into the starter's party
 * and 30 ask for it later). The host watches NOW: when it becomes a bank, the player that holds (or released in
 * the last 30 s) that bank's token is its owner; the others' scenes of that bank are refused until NOW changes
 * (the event finished, wherever op 549 ran), the owner leaves, or gives it up (the panel). Its morning step runs
 * on the owner (gate). The marriage / family events (relations.c, banks 107..143) stay the host's. */
static void chain_view(int bank, int owner);

static void chain_note(void)
{
    int i;
    MsgEventNote m;
    m.type = M_EVENTNOTE; m.op = EVN_CHAIN; m.player = (uint8_t)(s_chain.owner < 0 ? 0xFF : s_chain.owner);
    m.key = EVK_SUBEV(s_chain.bank); m.id = (uint32_t)s_chain.bank;
    for (i = 1; i < 4; i++) mp_lock_send(i, &m, sizeof m);
    s_chain.noteAt = now() | 1;
    chain_view(s_chain.bank, s_chain.owner);   /* the host's own player */
}

static void chain_set(int bank, int owner, const char *why)
{
    if (bank == s_chain.bank && owner == s_chain.owner) return;
    if (bank && owner >= 0) mp_log("events: town event bank %d is player %d's (%s)", bank, owner + 1, why);
    else if (bank) mp_log("events: town event bank %d has no owner (%s)", bank, why);
    else mp_log("events: town event bank %d over (%s)", s_chain.bank, why);
    s_chain.bank = bank; s_chain.owner = owner;
    chain_note();
}

/* the town event's owner from the token table: who holds EVK_SUBEV(bank), else who released it lately */
static int chain_starter(int bank)
{
    int i = tok_find(EVK_SUBEV(bank), 0);
    if (i < 0) return -1;
    if (s_tok[i].owner >= 0) return s_tok[i].owner;
    if (s_tok[i].relBy >= 0 && !elapsed(s_tok[i].relAt, CHAIN_RECENT)) return s_tok[i].relBy;
    return -1;
}

static void tick_chain(void)
{
    int b;
    if (s_chain.pollAt && !elapsed(s_chain.pollAt, CHAIN_POLL)) return;
    s_chain.pollAt = now() | 1;
    if (!RF4V(void *, RVA_g_gameFlagsBuffer)) return;
    b = read_flag(GF_REG_SUBEV_NOW, 9);
    if (b == s_chain.bank) {
        if (b && s_chain.owner >= 0 && others() && elapsed(s_chain.noteAt, CHAIN_NOTE)) chain_note();   /* late joiners */
        return;
    }
    if (!b) chain_set(0, -1, "REG_SUBEV_NOW cleared: op 549 ran");
    else if (b < 48 || b > 210 || relations_hosts_town_event(b)) chain_set(b, -1, "the host's own event");
    else { int o = chain_starter(b); chain_set(b, o, o >= 0 ? "started by that player" : "its starter is not known"); }
}

/* the owner gives the event up (panel), or leaves */
static void host_chain_release(int player, const char *why)
{
    if (s_chain.bank && s_chain.owner == player) chain_set(s_chain.bank, -1, why);
}

/* every PC: the owner note (on the host from chain_note). Told once when it changes. */
static void chain_view(int bank, int owner)
{
    int me = mp_player_index();
    char b[128];
    if (bank == s_chainView.bank && owner == s_chainView.owner) return;
    s_chainView.bank = bank; s_chainView.owner = owner;
    if (!bank || owner < 0 || !others()) return;
    if (owner == me) snprintf(b, sizeof b, "You started a town event: its steps are yours until it ends (F9 panel: give it up).");
    else snprintf(b, sizeof b, "Player %d started a town event: its steps are theirs.", owner + 1);
    toast(b);
}

/* the PC that runs a town event's type 62 morning step: its owner, else the host */
static int morning_runner(int bank)
{
    return s_chainView.bank == bank && s_chainView.owner > 0 && s_chainView.owner < 4 ? s_chainView.owner : 0;
}

/* ---- host: every-PC scenes pay once (DESIGN.md section 13, "Rewards applied once")
 * The map-bank defeat / area-cleared scenes run on every PC on the map (they open its barriers), and three of
 * them add prince points and tourists (tail 300 pc 0x0ECE +300 / +20, tail 347 pc 0x22FE and 0x34FC +2500 /
 * +150): SUM regions, so each PC's copy added them again. The first PC that asks pays; an op of the same scene
 * asked again within PAY_WINDOW is skipped. */
static struct { uint32_t id; int op; uint32_t at; int used; } s_paid[16];

static int host_pay_once(uint32_t id, int op)
{
    int i, freeI = -1, oldI = 0;
    for (i = 0; i < 16; i++) {
        if (s_paid[i].used && !elapsed(s_paid[i].at, PAY_WINDOW)) {
            if (s_paid[i].id == id && s_paid[i].op == op) return 0;
        } else if (freeI < 0) freeI = i;
        if ((int32_t)(s_paid[i].at - s_paid[oldI].at) < 0) oldI = i;
    }
    i = freeI >= 0 ? freeI : oldI;
    s_paid[i].used = 1; s_paid[i].id = id; s_paid[i].op = op; s_paid[i].at = now();
    return 1;
}

static void host_send_reply(int peer, uint8_t seq, uint32_t key, int granted, int holder, uint32_t delay)
{
    int i;
    MsgEventReply r;
    r.type = M_EVENTREPLY; r.seq = seq; r.granted = (uint8_t)(granted != 0);
    r.holder = (uint8_t)(holder < 0 ? 0xFF : holder); r.key = key;
    if (delay) for (i = 0; i < 8; i++) if (!s_replies[i].used) {
        s_replies[i].used = 1; s_replies[i].peer = peer; s_replies[i].r = r; s_replies[i].at = now() + delay;
        return;
    }
    mp_lock_send(peer, &r, sizeof r);
}

/* ------------------------------------------------------------------ this PC: held tokens */

static int held_find(uint32_t key)
{
    int i;
    for (i = 0; i < MAX_HELD; i++) if (s_held[i].used && s_held[i].key == key) return i;
    return -1;
}
static int  is_held(uint32_t key) { return held_find(key) >= 0; }
static void hold(uint32_t key)
{
    int i = held_find(key);
    if (i < 0) for (i = 0; i < MAX_HELD && s_held[i].used; i++) {}
    if (i >= MAX_HELD) { mp_log("events: held table full; %08X not tracked", key); return; }
    s_held[i].used = 1; s_held[i].key = key; s_held[i].relAt = 0;
}

static void release_now(uint32_t key)
{
    int i = held_find(key);
    if (i < 0) return;
    s_held[i].used = 0;
    if (mp_is_host()) host_release(0, key);
    else {
        MsgEvent m;
        m.type = M_EVENT; m.seq = 0; m.op = EV_RELEASE; m.key = key; m.id = 0;
        mp_lock_send(0, &m, sizeof m);
    }
}

static void schedule_release(uint32_t key)
{
    int i = held_find(key);
    if (i >= 0) s_held[i].relAt = (now() + RELEASE_DELAY) | 1;
}

static void run_add(uint8_t *vm, uint32_t key)
{
    int i, h = held_find(key);
    if (h >= 0) s_held[h].relAt = 0;   /* a scene of this key runs again: keep it */
    for (i = 0; i < MAX_RUN; i++) if (s_run[i].used && s_run[i].vm == vm) break;
    if (i == MAX_RUN) for (i = 0; i < MAX_RUN && s_run[i].used; i++) {}
    if (i == MAX_RUN) { schedule_release(s_run[0].key); i = 0; }
    s_run[i].used = 1; s_run[i].vm = vm; s_run[i].key = key;
}

/* the scene that ran under `key` on this vm is over */
static void run_end(int i)
{
    uint32_t key = s_run[i].key;
    int k;
    s_run[i].used = 0;
    for (k = 0; k < MAX_RUN; k++) if (s_run[k].used && s_run[k].key == key) return;
    schedule_release(key);
}

/* ------------------------------------------------------------------ requests */

/* a request of another waiter is in flight, or its answer has not been picked up yet: wait (one s_req) */
static int req_busy(uint32_t key)
{
    return (s_req.state == RQ_WAIT || s_req.state == RQ_DONE) && s_req.key != key;
}

static void on_reply(uint8_t seq, uint32_t key, int granted, int holder)
{
    if (s_req.state == RQ_WAIT && seq == s_req.seq && key == s_req.key) {
        s_req.granted = (uint8_t)granted; s_req.holder = (uint8_t)holder;
        s_req.state = RQ_DONE; s_req.t = now();
        return;
    }
    /* the answer to a request this PC gave up on: hand a grant straight back */
    if (granted && !is_held(key)) { hold(key); release_now(key); }
}

/* One step of "get token `key`". Called every frame by its waiter until it is not AQ_WAIT.
 * oneshot: EV_ACQUIRE_ONESHOT (the town event's owner does not refuse it). */
static int acquire_step(uint32_t key, uint32_t id, int *holder, int oneshot)
{
    *holder = -1;
    if (s_req.state == RQ_DONE && s_req.key != key) {   /* somebody else's result: drop it */
        if (s_req.granted && !is_held(s_req.key)) { hold(s_req.key); release_now(s_req.key); }
        s_req.state = RQ_IDLE;
    }
    if (s_req.state == RQ_WAIT && s_req.key != key) {   /* a different wait was abandoned */
        s_req.state = RQ_IDLE;                           /* its late reply is handed back by on_reply */
    }
    if (s_req.state == RQ_IDLE) {
        if (is_held(key)) return AQ_GRANTED;
        s_req.state = RQ_WAIT; s_req.seq++; s_req.key = key; s_req.id = id; s_req.t = now();
        if (mp_is_host()) {
            int h; uint32_t d;
            int g = host_acquire(0, key, id, oneshot, &h, &d);
            if (s_testDelay) {   /* pretend to be a guest: the answer arrives later */
                s_selfReply.used = 1; s_selfReply.seq = s_req.seq; s_selfReply.key = key;
                s_selfReply.granted = (uint8_t)g; s_selfReply.holder = (uint8_t)h; s_selfReply.at = now() + s_testDelay;
            } else on_reply(s_req.seq, key, g, h);
        } else {
            MsgEvent m;
            m.type = M_EVENT; m.seq = s_req.seq; m.op = (uint8_t)(oneshot ? EV_ACQUIRE_ONESHOT : EV_ACQUIRE); m.key = key; m.id = id;
            mp_lock_send(0, &m, sizeof m);
        }
    }
    if (s_req.state == RQ_WAIT) {
        if (!elapsed(s_req.t, EV_TIMEOUT)) return AQ_WAIT;
        mp_log("events: no answer from the host for %08X; running it anyway", key);
        s_req.state = RQ_IDLE;   /* a late grant is handed back by on_reply */
        return AQ_GRANTED;       /* fail open: an unreachable host must not freeze the story */
    }
    s_req.state = RQ_IDLE;       /* RQ_DONE for this key */
    if (!s_req.granted) { *holder = s_req.holder == 0xFF ? -1 : s_req.holder; return AQ_DENIED; }
    hold(key);
    return AQ_GRANTED;
}

/* ------------------------------------------------------------------ boss-room intro skip (v4)
 *
 * A boss room's entry scene (map bank, type 6 MapEnterScene / 15 WarpArrivalScene) spawns the boss
 * with SpawnEventActor, plays a cutscene (camera pans, walks, waits, the boss's roar animation, shake,
 * sound), then sets the fight up: the boss music (PlayMusic + FLG_BGM_NOT_RETURN), the room's fight
 * flags (e.g. SetFlagBit(99)), MakeActorUntameable, WarpMonstersToPlayer. When another player's fight
 * is already running here (monsters.c: a streamed boss), this PC's copy of that scene runs with its
 * choreography ops completing at once. It must not spawn a second boss: monsters.c binds a boss
 * already spawned here, or shows the streamed boss as a mirror. Other event actors, flags and music
 * setup still run. The player-walk ops still run so a late joiner can cross the arena entrance barrier;
 * their movement wait is honored while camera choreography is skipped. */
typedef char (__fastcall *OpFn)(void *ctx, uint8_t *vm);
static const struct { uint16_t op; uint32_t rva; uint8_t wait; } k_skipOps[] = {
    {   2, 0x1FAB50, 1 },   /* Wait: still yields one frame (the countdown is cleared) */
    {   4, 0x1FABC0, 1 },   /* WaitPlain */
    { 110, 0x1FCF20, 0 },   /* FaceEventActor */
    { 125, 0x1FBFA0, 0 },   /* MoveActorByOffsetFaceTravel */
    { 129, 0x1FC6D0, 0 },   /* WaitActorMoveDone */
    { 142, 0x204510, 1 },   /* WalkPlayerToAndFace: retain the entry scene's arena approach */
    { 145, 0x204A00, 1 },   /* WaitPlayerMoveDone: do not continue behind the barrier mid-walk */
    { 149, 0x204C50, 0 },   /* PlayPlayerAnim */
    { 152, 0x204F70, 0 },   /* WaitPlayerAnimDone */
    { 160, 0x214390, 0 },   /* WalkEventActorTo */
    { 162, 0x214960, 0 },   /* TurnEventActorToAngle */
    { 164, 0x214BC0, 0 },   /* WaitEventActorMoveDone */
    { 169, 0x215930, 0 },   /* WaitEventActorAnimDone */
    { 190, 0x20B830, 0 },   /* SetCameraTarget */
    { 195, 0x20BE50, 0 },   /* WaitCameraAtMark */
    { 197, 0x20BF20, 0 },   /* ShakeCamera */
    { 387, 0x21A680, 0 },   /* PlaySfxWithNpcRemap (the roar) */
    { 496, 0x201F50, 0 },   /* WalkCompanionToAndFace */
    { 498, 0x2024E0, 0 },   /* MoveCompanionByOffset */
    { 502, 0x202EE0, 1 },   /* finish waiting for companions; then the scene unregisters Search and sets barrier flag 99 */
};
#define N_SKIP ((int)(sizeof k_skipOps / sizeof k_skipOps[0]))
#define SKIP_COMPANION_WAIT 60
static OpFn s_skipOrig[N_SKIP];
static int  s_skipOk;
static OpFn s_spawnOrig[3];
static int  s_spawnSkipOk;
static const uint32_t k_spawnRva[3] = { 0x213660, 0x2138D0, 0x213AE0 };

/* An action op's argument i as Script_VMStep hands it to the handler: stack[n - 1] = argc, argument i at
 * stack[n - 3 - 2 i] (the handlers' own reads, e.g. Script_VMOp_SpawnEventActor +0x213660). */
static uint32_t vm_arg(uint8_t *vm, uint32_t i)
{
    uint32_t n, argc;
    uint32_t *stack;
    if (!vm) return UINT32_MAX;
    n = *(uint32_t *)(vm + VM_STACK_TOP);
    stack = *(uint32_t **)(vm + 0x28);
    if (!stack || n < 1) return UINT32_MAX;
    argc = stack[n - 1];
    if (argc <= i || n < 2 * argc + 1) return UINT32_MAX;
    return stack[n - 3 - 2 * i];
}

/* SpawnEventActor(char, key, x, y, facing): the character id is argument 0 (argument 1 is the event
 * actor key, 100 in every boss room; reading that one took the Dragon Room's key-200 actor for a boss) */
static uint32_t spawn_char_id(uint8_t *vm) { return vm_arg(vm, 0); }

static char spawn_op(int i, void *ctx, uint8_t *vm)
{
    uint32_t chr = spawn_char_id(vm);
    int skipped = s_skip.on && vm == s_skip.vm;
    /* A boss room's own setup scene: the skipped intro, or the scene that started here when its reachable
     * code is a boss setup (SC_BOSS). Any other scene (story, the clinic, Venti's room) spawns as usual: its
     * next ops wait on the actor it spawns, so suppressing it there froze the scene (2026-10-29). */
    int bossScene = skipped || (vm == s_started.vm && s_started.slot && s_started.slot[SLOT_LOADED]
                    && (scene_flags(s_started.slot, EV_SCENE_ID(s_started.kind, s_started.bank, s_started.pc),
                                    (uint32_t)s_started.pc) & SC_BOSS));
    if (chr >= 200 && chr <= 253 && bossScene) {
        int suppress = skipped && s_skip.noBossSpawn;
        int state = suppress ? 1 : monsters_boss_fight_state();
        /* The guarded op can run outside the original entry VM too (including a second local event chosen
         * from different story flags). Once this PC is mirroring, has adopted, or has already cleared the
         * other player's fight, no local event boss may take over the room. */
        if (state == 1 || state == 3 || state == 4) suppress = 1;
        if (suppress) {
            mp_log("events: suppressed duplicate boss spawn (op %d, character %u, fight state %d%s)",
                   153 + i, chr, state, skipped ? "" : ", other VM");
            return 0;
        }
    }
    if (s_skip.on && vm == s_skip.vm) {
        /* The C02 entry scene's temporary Search marker is not needed once its cutscene is skipped. */
        if (spawn_char_id(vm) == 269) { mp_log("events: skipped temporary Search actor in late boss entry"); return 0; }
    }
    return s_spawnOrig[i](ctx, vm);
}
/* Clock ops (mp.c "scene clock ops"): 465 SetCalendarPauseFlagFromBit0 (+0x20CD10: arg != 0 clears the run
 * byte, calendar work +60), 467 SetTime (+0x20CB70), 469 SetOrAddCalendarDate (+0x20C970). Each runs as is,
 * then mp.c gets the calendar before and after. */
static const uint32_t *clock_work(void);
void mp_scene_clock(int op, const uint32_t before[5], const uint32_t after[5], int pausedNow);   /* mp.c */
static OpFn s_clockOrig[3];
static const uint16_t k_clockOp[3]  = { 465, 467, 469 };
static const uint32_t k_clockRva[3] = { 0x20CD10, 0x20CB70, 0x20C970 };
static char clock_op(int i, void *ctx, uint8_t *vm)
{
    const uint32_t *w = clock_work();
    uint32_t before[5] = { 0 }, after[5] = { 0 };
    uint32_t arg = vm_arg(vm, 0);   /* op 465: bit 0 set = stop the clock (read before the op pops it) */
    char r;
    if (w) memcpy(before, w + 1, sizeof before);
    r = s_clockOrig[i](ctx, vm);
    w = clock_work();
    if (w && others()) {
        memcpy(after, w + 1, sizeof after);
        mp_scene_clock(k_clockOp[i], before, after, k_clockOp[i] != 465 ? 0 : arg == UINT32_MAX ? -1 : (int)(arg & 1));
    }
    return r;
}
#define CLOCK_W(i) static char __fastcall clock_w##i(void *c, uint8_t *v) { return clock_op(i, c, v); }
CLOCK_W(0) CLOCK_W(1) CLOCK_W(2)
static OpFn const k_clockW[] = { clock_w0, clock_w1, clock_w2 };

#define SPAWN_W(i) static char __fastcall spawn_w##i(void *c, uint8_t *v) { return spawn_op(i, c, v); }
SPAWN_W(0) SPAWN_W(1) SPAWN_W(2)
static OpFn const k_spawnW[] = { spawn_w0, spawn_w1, spawn_w2 };

/* a deferred map scene that starts (or was replaced) is no longer waited for */
static void def_drop(uint32_t id)
{
    int i;
    for (i = 0; i < DEF_MAX; i++) if (s_def[i].on && s_def[i].c.id == id) s_def[i].on = 0;
}

static char skip_op(int i, void *ctx, uint8_t *vm)
{
    char r;
    int playerWalk;
    if (!s_skip.on || vm != s_skip.vm) return s_skipOrig[i](ctx, vm);
    /* op 125 with actor 0 moves the player (ScriptAction_MoveActorToRelativeOffset_InterruptAi +0x1FBFA0:
     * target 0 = g_playerActor + offset): B02's entry walks the player 144 units into the arena with it, not
     * op 142. Done at once, the late joiner stayed outside and the barrier rose in front of it (2026-10-29). */
    playerWalk = k_skipOps[i].op == 142 || (k_skipOps[i].op == 125 && vm_arg(vm, 0) == 0);
    if (!k_skipOps[i].wait && !playerWalk) return 0;     /* done at once */
    if (playerWalk && s_skip.openBarrier) skip_barrier_open(); /* pass the arena seal during the scripted join */
    r = s_skipOrig[i](ctx, vm);
    if (k_skipOps[i].op == 502) {
        if (!r) s_skip.companionWaitAt = 0;
        else if (!s_skip.companionWaitAt) s_skip.companionWaitAt = now() ? now() : 1;
        else if (elapsed(s_skip.companionWaitAt, SKIP_COMPANION_WAIT)) {
            mp_log("events: companion settle wait timed out; continuing boss-room setup");
            s_skip.companionWaitAt = 0;
            r = 0;
        }
    }
    if (k_skipOps[i].op == 145 && !r) skip_barrier_restore();
    if (*(uint32_t *)(vm + VM_STATE) == 2) *(uint32_t *)(vm + VM_WAIT) = 0;
    return r;
}
#define SKIPW(i) static char __fastcall skip_w##i(void *c, uint8_t *v) { return skip_op(i, c, v); }
SKIPW(0) SKIPW(1) SKIPW(2) SKIPW(3) SKIPW(4) SKIPW(5) SKIPW(6) SKIPW(7) SKIPW(8) SKIPW(9)
SKIPW(10) SKIPW(11) SKIPW(12) SKIPW(13) SKIPW(14) SKIPW(15) SKIPW(16) SKIPW(17) SKIPW(18) SKIPW(19)
static OpFn const k_skipW[] = { skip_w0, skip_w1, skip_w2, skip_w3, skip_w4, skip_w5, skip_w6, skip_w7, skip_w8, skip_w9,
                                skip_w10, skip_w11, skip_w12, skip_w13, skip_w14, skip_w15, skip_w16, skip_w17, skip_w18, skip_w19 };
typedef char skipw_count_check[(sizeof k_skipW / sizeof k_skipW[0] == N_SKIP) ? 1 : -1];

static void skip_install(void)
{
    int i, ok = 0, spawnOk = 0;
    for (i = 0; i < N_SKIP; i++) {
        uint64_t expect = (uint64_t)(g_base + k_skipOps[i].rva), with = (uint64_t)k_skipW[i];
        char what[48];
        s_skipOrig[i] = (OpFn)(g_base + k_skipOps[i].rva);
        snprintf(what, sizeof what, "script op %u (boss intro skip)", k_skipOps[i].op);
        ok += patch_bytes(RVA_SceneActionTable + 8u * k_skipOps[i].op, (const uint8_t *)&expect, (const uint8_t *)&with, 8, what);
    }
    s_skipOk = ok == N_SKIP;   /* a slot that did not match keeps the game's handler (that op plays normally) */
    if (!s_skipOk) mp_log("events: boss intro skip: %d/%d script op slots patched", ok, N_SKIP);
    for (i = 0; i < 3; i++) {
        uint32_t op = 153u + (uint32_t)i;
        uint64_t expect = (uint64_t)(uintptr_t)RF4(k_spawnRva[i]);
        uint64_t with = (uint64_t)(uintptr_t)k_spawnW[i];
        char what[48];
        s_spawnOrig[i] = (OpFn)(uintptr_t)expect;
        snprintf(what, sizeof what, "script op %u (boss spawn guard)", op);
        spawnOk += patch_bytes(RVA_SceneActionTable + 8u * op, (const uint8_t *)&expect, (const uint8_t *)&with, 8, what);
    }
    s_spawnSkipOk = spawnOk == 3;
    if (!s_spawnSkipOk) mp_log("events: boss spawn guard: %d/3 script op slots patched", spawnOk);
    for (i = 0; i < 3; i++) {
        uint64_t expect = (uint64_t)(uintptr_t)RF4(k_clockRva[i]);
        uint64_t with = (uint64_t)(uintptr_t)k_clockW[i];
        char what[48];
        s_clockOrig[i] = (OpFn)(uintptr_t)expect;
        snprintf(what, sizeof what, "script op %u (scene clock)", k_clockOp[i]);
        patch_bytes(RVA_SceneActionTable + 8u * k_clockOp[i], (const uint8_t *)&expect, (const uint8_t *)&with, 8, what);
    }
}

static void skip_begin(uint8_t *vm, const EvClass *c, int state)
{
    char k[64];
    skip_barrier_restore();
    s_skip.on = 1; s_skip.vm = vm; s_skip.id = c->id;
    s_skip.noBossSpawn = state == 1 || state == 4;
    s_skip.openBarrier = state != 2;
    s_skip.pc = *(uint32_t *)(vm + VM_PC); s_skip.pcAt = now(); s_skip.kicks = 0; s_skip.companionWaitAt = 0;
    /* Let a late joiner cross at once, before the walk op runs. The scene's own SetFlagBit(99, 1) still runs
     * (op 443 is not skipped) and raises this player's seal behind it. Forcing flag 99 on here left it set for
     * good when the "intro" was not a boss room (the clinic) or ended before the seal op: the flag is saved,
     * and only a boss room's leave / defeat scene clears it (MAP_DUNG_B11 sealed after a reload, 2026-10-29). */
    if (s_skip.openBarrier) skip_barrier_open();
    def_drop(c->id);   /* it runs now */
    if (state == 4)
        mp_log("events: %s: this PC adopted the active boss; its room setup runs without another boss spawn", key_name(c->id, k, sizeof k));
    else if (state == 1)
        mp_log("events: %s: another player's boss is active; its room setup runs without spawning a duplicate", key_name(c->id, k, sizeof k));
    else
        mp_log("events: %s: %s; its intro runs without the cutscene", key_name(c->id, k, sizeof k),
               state == 2 ? "the boss was already defeated here" : "another player's boss fight is running here");
    if (state != 2) toast("Boss fight in progress: joining it.");
}

/* state 3: the authority here won this room's fight on its visit: refuse the intro (it would spawn a
 * boss on this PC alone), as the room is for that player */
static void boss_room_cleared(const EvClass *c)
{
    char k[64];
    mp_log("events: %s: the boss here was already defeated by the player who stayed; the intro is refused",
           key_name(c->id, k, sizeof k));
    toast("The boss here was already defeated.");
}

/* the bank slot's scene spawns event actors, and it is a map entry scene (type 6 / 15) */
static int boss_intro(uint8_t *vm, const EvClass *c)
{
    const uint8_t *slot = *(uint8_t *const *)(vm + VM_BANK);
    /* map enter / warp arrival scenes, and walk-in boxes that start a fight (a boss room whose fight
     * begins at a box: refused, the late player stood frozen until the boss died, 2026-10-20) */
    return (c->policy == POL_DEFER || c->box) && slot && (scene_flags(slot, c->id, (uint32_t)c->pc) & SC_BOSS);
}

/* ------------------------------------------------------------------ festival contests together
 *
 * Volkanon's FestivalTalkDuring scenes (primary bank 3, type 24, festivals 1..7) end in EndDialogue +
 * op 559 StartFestivalContest (Script_VMOp_SpawnFestivalSceneEvent +0x2191E0): it spawns the contest task
 * (SceneEvent_TickLifecycleStateMachine +0x1DC540, subtype 1..7 = ONI/EAT/MOKO/MATO/YUKI/QUIZ/PET) on this
 * PC, which builds its rivals from this PC's villagers (Scene_BuildNpcRoster, the gameplay RNG) and runs
 * the contest map scenes (map bank 48, type 24 rules / quiz rounds, type 25 results and prize). So each
 * PC runs its own contest; what the players share is the moment it starts. The lobby: a Volkanon scene
 * runs without a token; at its op 559 this PC joins the host's lobby and the op answers "not done" (1:
 * Script_VMStep keeps the VM on that statement in state 3 and calls it again next frame) until the host
 * says go: when every player on that map has joined, or 60 s after the first joined. A player who reaches
 * op 559 while that contest runs is refused (the op is skipped; the scene's RET follows). */
#define FES_OP                     559
#define RVA_Op559_SpawnFestival    0x2191E0   /* Script_VMOp_SpawnFestivalSceneEvent */
#define RVA_FesResolvePhase        0x221400   /* NpcActionEntry_ResolveForFestivalPhase(out, ctx, slot, subtype) */
#define SITE_FesResolvePhase       0x1F0561   /* NpcAi_PerFrameTick: the contest's phase scene, type 23 + REG_FES_STATUS */
#define SITE_FesReadStatus         0x1F0592   /* NpcAi_PerFrameTick: REG_FES_STATUS == 2 -> the held item is used up */
#define RVA_FesScenePending        0xE3CBB5   /* byte: the contest asks for its next phase scene (subtype) */
#define SCENE_FES_MODE             533        /* contest work (= g_currentScene): bit 3 game-only (trophy-room replay),
                                                 high nibble the phase (1 at state 1, 2 at state 4) */
#define GF_REG_FESTA               1196       /* 5 bits: today's festival */
#define GF_REG_FES_STATUS          1231       /* 2 bits: festival phase */
#define GF_FLG_FES_ENTRY           1201       /* 1 bit: entered today's judged contest (per PC, k_gameFlagsOwn) */
#define GF_REG_FES_WORK            1202       /* 9 bits: contest work (per PC) */
#define GF_REG_FES_WORK_U6         1211       /* 6 bits: contest work 2 (per PC) */
#define GF_REG_FES_1ST             1226       /* 5 bits each: placings, 24 = no one (per PC) */
#define GF_REG_FES_2ND             1105
#define GF_REG_FES_3RD             1110
#define GF_FLG_FES_PRESENT_FIRST   1233       /* FLG_VIZNAR_FES_PRESENT .. FLG_CHILD_W_FES_PRESENT (1255): per PC */
#define GF_FLG_FES_PRESENT_LAST    1255
#define FES_JUDGED_END             18         /* Volkanon's results hour is 17; NpcAi_PerFrameTick closes 8..17 at 18:00 */
#define RVA_GameFlags_WriteField   0x1D7570   /* (bit, width, mode, value); mode 0 = GameFlags_WritePackedBits, MSB first */
#define RVA_g_calendarTask         0xE96008   /* Task_t*: work +0xB0 = {sec Q12, minute, hour, day 1..30, season, year} */
#define SITE_FesTalkPhase          0x1F9538   /* Npc_DispatchPendingOrDateGatedEvent (+0x1F94E0): a villager's festival
                                                 talk on a festival day, type 23 + REG_FES_STATUS */
#define LOBBY_MAX        (60 * 60)            /* host: the contest starts at the latest this long after the first joiner */
#define LOBBY_GUEST_MAX  (LOBBY_MAX + 20 * 60) /* a joiner with no start from the host runs anyway (fail open) */
#define LOBBY_NOTE       60                   /* host: lobby notes this often */
#define LOBBY_ALONE      300                  /* a waiting player unsynced this long runs its contest alone */
#define FES_RUN_MAX      (20 * 60 * 60)       /* host: a contest nobody reported done is forgotten */
#define FES_NOSCENE      600                  /* the contest task never came up: over */
#define FES_TOAST        240

static OpFn s_op559Orig;
typedef char (__fastcall *PhaseFn)(uint32_t *out, void *base, unsigned int slot, int sub);

static int bitcount(uint8_t m) { int n = 0; while (m) { n += m & 1; m >>= 1; } return n; }
static int lowest(uint8_t m)   { int i; for (i = 0; i < 4; i++) if (m & (1u << i)) return i; return -1; }

static void fes_toast(const char *msg)
{
    mp_log("events: %s", msg);
    if (s_toastOn) hud_toast(msg);
}

/* ---- host: the lobby */

static void lobby_send_to(int p, int op, int player, uint32_t id)
{
    MsgEventNote m;
    if (p == 0) { fes_on_note(op, player, id); return; }   /* the host's own player */
    m.type = M_EVENTNOTE; m.op = (uint8_t)op; m.player = (uint8_t)player; m.key = EVK_FESTIVAL; m.id = id;
    mp_lock_send(p, &m, sizeof m);
}
static void lobby_send(int op, int player, uint32_t id)
{
    int i;
    for (i = 0; i < 4; i++) lobby_send_to(i, op, player, id);
}

static uint8_t lobby_need(void)
{
    uint8_t m = s_lob.joined;
    int i;
    for (i = 0; i < 4; i++) if (mp_player_room(i) == (int)s_lob.room) m |= (uint8_t)(1u << i);
    if ((s_testBusy & TB_FESTA) && s_testArmed == 1) m |= 8;   /* test: player 4 is there and never joins */
    return m;
}

static void lobby_note(void)
{
    uint32_t gone = now() - s_lob.openedAt, left = gone >= LOBBY_MAX ? 0 : (LOBBY_MAX - gone + 59) / 60;
    if (left > 255) left = 255;
    s_lob.noteAt = now() | 1;
    lobby_send(EVN_FES_LOBBY, lowest(s_lob.joined), (uint32_t)s_lob.joined | (uint32_t)s_lob.need << 4
               | (uint32_t)s_lob.room << 8 | left << 24);
}

static void lobby_go(const char *why)
{
    s_lob.state = LB_RUN; s_lob.run = s_lob.joined; s_lob.runAt = now();
    mp_log("events: festival %d contest starts for players mask %X (%s; waited for mask %X)", s_lob.festa,
           s_lob.run, why, s_lob.need);
    lobby_send(EVN_FES_GO, lowest(s_lob.run), s_lob.run);
}

/* player p's Volkanon scene reached op 559 on `room`. 1 = in the lobby (or its contest already started),
 * 0 = refused (*holder: a contestant, or the player running a trophy-room replay) */
static int host_fes_join(int p, uint16_t room, int festa, int *holder)
{
    uint8_t bit = (uint8_t)(1u << p);
    int t = tok_find(EVK_FESTIVAL, 0);
    *holder = -1;
    if (t >= 0 && s_tok[t].owner >= 0 && s_tok[t].owner != p) { *holder = s_tok[t].owner; return 0; }
    if ((s_testBusy & TB_STORY) && s_testArmed == 1) { *holder = 3; return 0; }   /* busy=story holds the festival too */
    if (s_lob.state == LB_RUN) {
        if (s_lob.run & bit) { lobby_send_to(p, EVN_FES_GO, lowest(s_lob.run), bit); return 1; }
        *holder = lowest(s_lob.run);
        return 0;
    }
    if (s_lob.state == LB_IDLE) {
        memset(&s_lob, 0, sizeof s_lob);
        s_lob.state = LB_OPEN; s_lob.room = room; s_lob.festa = festa; s_lob.openedAt = now();
        mp_log("events: festival %d lobby opened by player %d on room %u", festa, p + 1, room);
    } else if (room != s_lob.room) {
        mp_log("events: player %d joins the festival lobby from room %u (the lobby is on room %u)", p + 1, room, s_lob.room);
    }
    s_lob.joined |= bit;
    s_lob.noteAt = 0;   /* a note goes out with the next tick */
    return 1;
}

/* player p left the lobby before the start, or its contest is over */
static void host_fes_leave(int p)
{
    uint8_t bit = (uint8_t)(1u << p);
    if (s_lob.state == LB_OPEN && (s_lob.joined & bit)) {
        s_lob.joined &= (uint8_t)~bit;
        s_lob.noteAt = 0;
        if (!s_lob.joined) { mp_log("events: festival lobby closed (nobody waits)"); s_lob.state = LB_IDLE; }
    } else if (s_lob.state == LB_RUN && (s_lob.run & bit)) {
        s_lob.run &= (uint8_t)~bit;
        mp_log("events: player %d's festival contest is over", p + 1);
        if (!s_lob.run) { mp_log("events: festival contest over for everyone"); s_lob.state = LB_IDLE; }
    }
}

static void tick_lobby(void)
{
    if (s_lob.state == LB_OPEN) {
        s_lob.need = lobby_need();
        if (!(s_lob.need & ~s_lob.joined)) { lobby_go("everyone on the map joined"); return; }
        if (elapsed(s_lob.openedAt, LOBBY_MAX)) { lobby_go("waited 60 s"); return; }
        if (!s_lob.noteAt || elapsed(s_lob.noteAt, LOBBY_NOTE)) lobby_note();
    } else if (s_lob.state == LB_RUN && elapsed(s_lob.runAt, FES_RUN_MAX)) {
        mp_log("events: festival contest of mask %X never reported done; forgotten", s_lob.run);
        s_lob.state = LB_IDLE;
    }
}

/* ---- this PC */

static void fes_send(int op)
{
    uint16_t room = RF4V(uint16_t, RVA_g_currentRoomId);
    int festa = read_flag(GF_REG_FESTA, 5);
    if (mp_is_host()) {
        int h;
        if (op != EV_FES_JOIN) host_fes_leave(0);
        else if (!host_fes_join(0, room, festa, &h)) fes_on_note(EVN_FES_REFUSED, h, (uint32_t)mp_player_index());
    } else {
        MsgEvent m;
        m.type = M_EVENT; m.seq = 0; m.op = (uint8_t)op; m.key = EVK_FESTIVAL; m.id = (uint32_t)room | (uint32_t)festa << 16;
        mp_lock_send(0, &m, sizeof m);
    }
}

static void fes_wait_toast(int force)
{
    char b[128];
    if (!force && s_fes.toastAt && !elapsed(s_fes.toastAt, FES_TOAST)) return;
    s_fes.toastAt = now() | 1;
    if (s_fes.noteAt) snprintf(b, sizeof b, "Waiting for the other players: talk to Volkanon to join (%d/%d, %us)",
                               bitcount(s_fes.joined), bitcount(s_fes.need), (unsigned)s_fes.secs);
    else snprintf(b, sizeof b, "Waiting for the other players: talk to Volkanon to join");
    fes_toast(b);
}

/* a lobby note from the host (or, on the host, from its own lobby) */
static void fes_on_note(int op, int player, uint32_t id)
{
    uint8_t me = (uint8_t)(1u << (mp_player_index() & 3));
    char b[128];
    if (op == EVN_FES_LOBBY) {
        int changed = bitcount((uint8_t)(id & 15)) != bitcount(s_fes.joined) || bitcount((uint8_t)((id >> 4) & 15)) != bitcount(s_fes.need);
        s_fes.joined = (uint8_t)(id & 15); s_fes.need = (uint8_t)((id >> 4) & 15);
        s_fes.room = (uint16_t)(id >> 8); s_fes.secs = (uint8_t)(id >> 24); s_fes.first = player; s_fes.noteAt = now() | 1;
        if (s_fes.state == FS_WAIT) fes_wait_toast(changed);
        else if (s_fes.state == FS_IDLE && !(s_fes.joined & me) && (s_fes.need & me)
                 && s_fes.room == RF4V(uint16_t, RVA_g_currentRoomId) && (!s_fes.toastAt || elapsed(s_fes.toastAt, 2 * FES_TOAST))) {
            s_fes.toastAt = now() | 1;
            snprintf(b, sizeof b, "Player %d is waiting for the festival contest: talk to Volkanon to join (%d/%d, %us)",
                     player + 1, bitcount(s_fes.joined), bitcount(s_fes.need), (unsigned)s_fes.secs);
            fes_toast(b);
        }
    } else if (op == EVN_FES_GO) {
        if (!(id & me)) return;
        if (s_fes.state == FS_WAIT) s_fes.go = 1;
        else if (s_fes.state != FS_RUN) fes_send(EV_FES_DONE);   /* no longer waiting: not a contestant */
    } else if (op == EVN_FES_REFUSED) {
        if ((int)id == mp_player_index() && s_fes.state == FS_WAIT) { s_fes.refused = 1; s_fes.holder = player; }
    }
}

static void fes_begin_run(void)
{
    s_fes.state = FS_RUN; s_fes.t = now(); s_fes.seen = 0; s_fes.overSince = 0;
}

/* script op 559 (slot of g_sceneActionHandlerTable): the lobby's hold. Returns 1 = not done yet */
static char __fastcall fes_op559(void *ctx, uint8_t *vm)
{
    if (s_fes.state == FS_WAIT && vm == s_fes.vm) {
        char b[96];
        if (s_fes.refused) {
            s_fes.state = FS_IDLE;
            if (s_fes.holder >= 0 && s_fes.holder < 4) snprintf(b, sizeof b, "The contest has already started (Player %d is in it).", s_fes.holder + 1);
            else snprintf(b, sizeof b, "The contest has already started.");
            fes_toast(b);
            return 0;   /* skipped: the talk ends with its RET */
        }
        /* A guest's resync (M_LOADED) takes it out of the host's lobby and leaves it unsynced for a moment:
         * it joins again once synced, and runs alone only when the session stays away (before, the first
         * unsynced frame started its contest at once, and a resync left it waiting the full 80 s) */
        if (others()) {
            s_fes.aloneSince = 0;
            if (s_fes.lost) { s_fes.lost = 0; mp_log("events: festival lobby: synced again; joining again"); fes_send(EV_FES_JOIN); }
        } else {
            if (!s_fes.aloneSince) s_fes.aloneSince = now() | 1;
            s_fes.lost = 1;
        }
        if (s_fes.go || (!others() && elapsed(s_fes.aloneSince, LOBBY_ALONE)) || elapsed(s_fes.t, LOBBY_GUEST_MAX)) {
            if (s_fes.go) fes_toast(bitcount(s_fes.joined) > 1 ? "The contest starts for everyone!" : "The contest starts!");
            else mp_log("events: festival lobby: %s; the contest starts here", others() ? "no start from the host" : "the session ended");
            fes_begin_run();
            return s_op559Orig(ctx, vm);
        }
        fes_wait_toast(0);
        return 1;
    }
    if (vm && vm == s_fes.armVm && s_fes.state == FS_IDLE && others()) {
        const uint8_t *slot = *(uint8_t *const *)(vm + VM_BANK);
        s_fes.armVm = NULL;
        if (slot && *(const int32_t *)(slot + SLOT_KIND) == 1 && *(const int32_t *)(slot + SLOT_INDEX) == s_fes.armBank) {
            s_fes.state = FS_WAIT; s_fes.vm = vm; s_fes.bank = s_fes.armBank; s_fes.t = now();
            s_fes.go = 0; s_fes.refused = 0; s_fes.holder = -1; s_fes.toastAt = 0; s_fes.noteAt = 0;
            s_fes.aloneSince = 0; s_fes.lost = 0;
            mp_log("events: festival contest: joining the lobby (room %u)", RF4V(uint16_t, RVA_g_currentRoomId));
            fes_send(EV_FES_JOIN);
            fes_wait_toast(1);
            return 1;
        }
    }
    return s_op559Orig(ctx, vm);
}

/* The contest's own phase (1 during, 2 after) while a contest (not a trophy-room replay) runs here with
 * other players in the session; 0 otherwise. NpcAi_PerFrameTick picks the contest's phase scene by the
 * shared REG_FES_STATUS (type 23 + status); another player's contest ending first set it to 2 here, and
 * this PC's next quiz / monster-contest round would have started the results scene (and its prize) early.
 * The game itself uses this phase for replays (game-only mode, bit 3). */
static int fes_own_phase(void)
{
    uint8_t *scene;
    int p;
    if (!others() || !(scene = RF4V(uint8_t *, RVA_g_currentScene)) || (scene[SCENE_FES_MODE] & 8)) return 0;
    p = scene[SCENE_FES_MODE] >> 4;
    return (p == 1 || p == 2) ? p : 0;
}

static char __fastcall fes_phase_hook(uint32_t *out, void *base, unsigned int slot, int sub)
{
    uint8_t *scene, save;
    char r;
    if (!fes_own_phase()) return ((PhaseFn)RF4(RVA_FesResolvePhase))(out, base, slot, sub);
    scene = RF4V(uint8_t *, RVA_g_currentScene);
    save = scene[SCENE_FES_MODE];
    scene[SCENE_FES_MODE] = (uint8_t)(save | 8);   /* for this call only: the resolver reads the contest's phase */
    r = ((PhaseFn)RF4(RVA_FesResolvePhase))(out, base, slot, sub);
    scene[SCENE_FES_MODE] = save;
    return r;
}

static char __fastcall fes_status_hook(int *out, char sel, int bit, int width)
{
    int p = fes_own_phase();
    if (p && out && !sel && bit == GF_REG_FES_STATUS && width == 2) { *out = p; return 1; }
    return ((ReadFieldFn)RF4(RVA_GameFlags_ReadField))(out, sel, bit, width);
}

/* the contest's phase scenes (map bank, type 24 FestivalTalkDuring / 25 FestivalTalkAfter) */
static int fes_phase_scene(uint8_t *vm, const EvClass *c)
{
    const uint8_t *slot = *(uint8_t *const *)(vm + VM_BANK);
    return c->kind == 2 && slot && (bank_has(slot, 24, (uint32_t)c->pc, NULL) || bank_has(slot, 25, (uint32_t)c->pc, NULL));
}

/* ---- festival days beyond the contests (DESIGN.md section 13, "Festival days")
 *
 * Judged fishing contests (festivals 8..11): a player registers with Volkanon in the day (FLG_FES_ENTRY, per
 * PC) and talks to him again at 17:00 for the results (warp 3700, above). The results scene sets the shared
 * REG_FES_STATUS to 2; that reached the other entrants at once, so their Volkanon answered with his "after"
 * lines (Npc_DispatchPendingOrDateGatedEvent resolves the talk as type 23 + REG_FES_STATUS) and they never got
 * their results or prize. For an entrant not judged yet, before 18:00 (when every PC's NpcAi_PerFrameTick
 * closes the festival itself), the festival talk is resolved with phase 1: the flag reads 1 for that call
 * only (its dword is put back as it was; the sync never sees it). Pure: tests/events_test.c. */
static int fes_judged_waiting(int festa, int entry, int status, int hour)
{
    return festa >= 8 && festa <= 11 && entry == 1 && status == 2 && hour < FES_JUDGED_END;
}

/* The game day of a clock reading: a day starts at 6:00 (Day_OnAdvance, Calendar_TimeAdvance call +0x85815). */
static int32_t fes_day_key(uint32_t day, uint32_t season, uint32_t year, uint32_t hour)
{
    int32_t k = ((int32_t)year * 4 + (int32_t)season) * 30 + (int32_t)day - 1;
    return hour < 6 ? k - 1 : k;
}

typedef char (__fastcall *WriteFieldFn)(int bit, int width, char mode, int value);
static void write_flag(int bit, int width, int value)
{
    if (RF4V(void *, RVA_g_gameFlagsBuffer)) ((WriteFieldFn)RF4(RVA_GameFlags_WriteField))(bit, width, 0, value);
}
static void skip_barrier_open(void)
{
    if (s_skipBarrierOpen || !RF4V(void *, RVA_g_gameFlagsBuffer)) return;
    s_skipBarrierWasSet = read_flag(4195, 1); /* zone-2 flag 99, this PC's boss-room barrier */
    write_flag(4195, 1, 0);
    s_skipBarrierOpen = 1;
    mp_log("events: temporarily opened this player's boss barrier for the late-join walk");
}
static void skip_barrier_restore(void)
{
    if (!s_skipBarrierOpen) return;
    write_flag(4195, 1, s_skipBarrierWasSet | read_flag(4195, 1));   /* keep a seal the scene raised meanwhile */
    s_skipBarrierOpen = 0;
    mp_log("events: restored this player's boss barrier after the late-join walk");
}
static uint32_t *flag_dword(int bit)   /* the u32 of the flag bits holding bit (GameFlags_WritePackedBits' layout) */
{
    uint8_t *buf = RF4V(uint8_t *, RVA_g_gameFlagsBuffer), *bits;
    return buf && (bits = *(uint8_t **)(buf + 8)) ? (uint32_t *)bits + (bit >> 5) : NULL;
}
static const uint32_t *clock_work(void)
{
    uint8_t *task = RF4V(uint8_t *, RVA_g_calendarTask);
    return task ? *(const uint32_t **)(task + TASK_WORK_BUFFER) : NULL;
}

static char __fastcall fes_talk_hook(uint32_t *out, void *base, unsigned int slot, int sub)
{
    static uint32_t loggedAt;
    const uint32_t *w = clock_work();
    uint32_t *dw = flag_dword(GF_REG_FES_STATUS), save;
    int festa;
    char r;
    if (!others() || !w || !dw || (festa = read_flag(GF_REG_FESTA, 5)) != sub
        || !fes_judged_waiting(festa, read_flag(GF_FLG_FES_ENTRY, 1), read_flag(GF_REG_FES_STATUS, 2), (int)w[2]))
        return ((PhaseFn)RF4(RVA_FesResolvePhase))(out, base, slot, sub);
    save = *dw;
    write_flag(GF_REG_FES_STATUS, 2, 1);
    if (read_flag(GF_REG_FES_STATUS, 2) != 1) { *dw = save; return ((PhaseFn)RF4(RVA_FesResolvePhase))(out, base, slot, sub); }
    r = ((PhaseFn)RF4(RVA_FesResolvePhase))(out, base, slot, sub);
    *dw = save;
    if (!loggedAt || elapsed(loggedAt, 600)) {
        loggedAt = now() | 1;
        mp_log("events: festival %d: this player's judged results are still due (another player's are over); festival talk uses phase 1", festa);
    }
    return r;
}

/* A guest's own festival registers (k_gameFlagsOwn) never got the game's morning reset: Day_OnAdvance's
 * event checks (+0x1F0C00: REG_FES_1ST..3RD = 24, FLG_FES_ENTRY = 0) are the host's, and the global morning
 * scene (type 8, game event 12: FLG_FES_ENTRY, REG_FES_WORK / _U6 and the 23 FLG_*_FES_PRESENT = 0) is queued
 * only while g_sceneAuxControlFlags (+0xE3CB88) bit 0x10 is clear, which only those event checks clear. A
 * guest kept yesterday's entry (no new registration, results from an old count) and every villager's
 * festival present stayed given. A synced guest resets them itself when the game day changes, and when it
 * joins a world (they came from the host's save). REG_FES_WORK / _U6 are reset every morning (the game
 * does it on festival mornings; nothing reads them on other days). */
static struct { int seen; int32_t key; } s_gm;

static void fes_own_morning(const char *why)
{
    int b;
    write_flag(GF_FLG_FES_ENTRY, 1, 0);
    write_flag(GF_REG_FES_WORK, 9, 0);
    write_flag(GF_REG_FES_WORK_U6, 6, 0);
    write_flag(GF_REG_FES_1ST, 5, 24);
    write_flag(GF_REG_FES_2ND, 5, 24);
    write_flag(GF_REG_FES_3RD, 5, 24);
    for (b = GF_FLG_FES_PRESENT_FIRST; b <= GF_FLG_FES_PRESENT_LAST; b++) write_flag(b, 1, 0);
    mp_log("events: this player's festival registers and festival presents reset (%s)", why);
}

static void tick_guest_morning(void)
{
    const uint32_t *w;
    int32_t key;
    if (mp_is_host() || !others() || !RF4V(void *, RVA_g_gameFlagsBuffer) || !(w = clock_work())) return;
    key = fes_day_key(w[3], w[4], w[5], w[2]);
    if (!s_gm.seen) { s_gm.seen = 1; s_gm.key = key; fes_own_morning("joined the host's world"); }
    else if (key != s_gm.key) {
        if (key > s_gm.key) {
            fes_own_morning("new day");
            /* this player's town event: its morning step runs here (tick_morning) */
            if (s_chainView.bank && s_chainView.owner == mp_player_index()) { s_morning.due = 1; s_morning.at = now(); }
        }
        s_gm.key = key;
    }
}

static void tick_fes(void)
{
    if (s_fes.state == FS_WAIT) {
        uint8_t *vm = s_fes.vm, *slot = vm ? *(uint8_t **)(vm + VM_BANK) : NULL;
        if (!vm || vm_state(vm) != 3 || !slot || *(int32_t *)(slot + SLOT_INDEX) != s_fes.bank || *(int32_t *)(slot + SLOT_KIND) != 1) {
            mp_log("events: festival lobby: the waiting scene went away");
            s_fes.state = FS_IDLE;
            if (others() || mp_is_host()) fes_send(EV_FES_LEAVE);   /* the host's own lobby too, even alone */
        }
    } else if (s_fes.state == FS_RUN) {
        uint8_t *vm = *(uint8_t **)(ctx_block() + CTX_VM);
        if (RF4V(void *, RVA_g_currentScene)) { s_fes.seen = 1; s_fes.overSince = 0; return; }
        if ((s_fes.seen && (!vm || vm_state(vm) == 1 || vm_state(vm) == 5) && !RF4V(uint8_t, RVA_FesScenePending))
            || (!s_fes.seen && elapsed(s_fes.t, FES_NOSCENE))) {
            if (!s_fes.overSince) { s_fes.overSince = now() | 1; return; }
            if (!elapsed(s_fes.overSince, RELEASE_DELAY)) return;
            mp_log("events: festival contest over here");
            s_fes.state = FS_IDLE;
            /* the host tells its own lobby even when the guests have gone meanwhile: it stayed LB_RUN for
             * 20 min and refused every later contest ("already started, Player 1") */
            if (others() || mp_is_host()) fes_send(EV_FES_DONE);
        } else s_fes.overSince = 0;
    }
}

static void fes_install(void)
{
    uint64_t expect = (uint64_t)(g_base + RVA_Op559_SpawnFestival), with = (uint64_t)fes_op559;
    int n;
    s_op559Orig = (OpFn)(g_base + RVA_Op559_SpawnFestival);
    s_fesOk = patch_bytes(RVA_SceneActionTable + 8u * FES_OP, (const uint8_t *)&expect, (const uint8_t *)&with, 8,
                          "script op 559 (festival lobby)");
    n = hook_call(SITE_FesResolvePhase, RVA_FesResolvePhase, (void *)fes_phase_hook)
      + hook_call(SITE_FesReadStatus, RVA_GameFlags_ReadField, (void *)fes_status_hook)
      + hook_call(SITE_FesTalkPhase, RVA_FesResolvePhase, (void *)fes_talk_hook);
    if (!s_fesOk) mp_log("events: op 559 not hooked; festival contests stay one player at a time");
    if (n != 3) mp_log("events: festival phase hooks %d/3", n);
}

/* ---- a fishing entrant's catches after another player's results
 *
 * The global FishingCatch scene (bank 1120 type 9, started by Fishing_ProcessCatch at +0x1F3B5D) counts a
 * judged-fishing catch into REG_FES_WORK only while (FLG_FES_ENTRY == 1) && (REG_FES_STATUS < 2). The first
 * entrant's results set the shared REG_FES_STATUS to 2 (the results scene, tail bank 48 pc 0x0D34), so the
 * other entrants' catches stopped counting. A script expression reads a game flag through the scene host's
 * read callback (Script_StackSlot_NormalizeToInt32 +0x23DEC0 case 2: call [host +0x28](out, bit, width,
 * host +0x68), host = vm +0x18), which ScriptTask_FirstTimeInit (+0x1EE124) sets to
 * SceneState_ReadGameFlagField (+0x1F4330). That callback is wrapped (the pointer in the heap host, put back
 * by every world load's init and re-wrapped here); while the FishingCatch scene runs on this PC for an
 * entrant whose results are still due (fes_judged_waiting), REG_FES_STATUS reads 1 for it. Nothing is
 * written; the shared flag stays 2. */
#define RVA_SceneState_ReadGameFlagField 0x1F4330   /* (int *out, bit, width, userdata) -> 1 */
#define VM_HOST            0x18                   /* ScriptVMContext_t: SceneState_t* host */
#define HOST_READ_FLAG     0x28                   /* SceneState_t: the game-flag read callback */
typedef char (__fastcall *HostReadFn)(int *out, unsigned int bit, unsigned int width, void *ud);
static uint8_t *s_fishVm;                         /* the VM running the FishingCatch scene here */

static int fes_entrant_waiting(void)
{
    const uint32_t *w = clock_work();
    return others() && w && fes_judged_waiting(read_flag(GF_REG_FESTA, 5), read_flag(GF_FLG_FES_ENTRY, 1),
                                               read_flag(GF_REG_FES_STATUS, 2), (int)w[2]);
}

static char __fastcall fes_var_read_hook(int *out, unsigned int bit, unsigned int width, void *ud)
{
    static uint32_t loggedAt;
    char r = ((HostReadFn)RF4(RVA_SceneState_ReadGameFlagField))(out, bit, width, ud);
    uint8_t *vm = *(uint8_t **)(ctx_block() + CTX_VM);
    if (r && out && *out == 2 && bit == GF_REG_FES_STATUS && width == 2 && s_fishVm && vm == s_fishVm
        && fes_entrant_waiting()) {
        *out = 1;
        if (!loggedAt || elapsed(loggedAt, 600)) {
            loggedAt = now() | 1;
            mp_log("events: fishing catch: this player's judged results are still due; the catch counts (REG_FES_STATUS read as 1)");
        }
    }
    return r;
}

static void tick_fish_read(void)
{
    uint8_t *vm = *(uint8_t **)(ctx_block() + CTX_VM), *host;
    void **cb, *orig = (void *)RF4(RVA_SceneState_ReadGameFlagField);
    if (s_fishVm && (s_fishVm != vm || vm_state(vm) == 1 || vm_state(vm) == 5)) s_fishVm = NULL;
    if (!vm || !(host = *(uint8_t **)(vm + VM_HOST))) return;
    cb = (void **)(host + HOST_READ_FLAG);
    if (*cb == orig) *cb = (void *)fes_var_read_hook;   /* a new world's host: wrap its callback again */
}

/* ---- leave scenes while another player is still in that room (DESIGN.md section 5, Puzzle switches)
 *
 * A map's type 7 MapLeaveScene runs on the PC whose player left (game event 25). The Rune Prana lever rooms
 * (M37/M39/M40/M43/M44/M59, tail banks 762/764/765/768/769/784) clear their colour switch's flag and the
 * seal door's cleared flag (e.g. SetFlagBit(504, 0); SetFlagBit(503, 0)), so the next visit can run the
 * ambush again. Those flags are shared: a player still in that room saw its lever reset and could run the
 * ambush a second time. Now, when another player is in the room left, the flag writes of such a scene (one
 * whose only action op is 443) are taken back right after its first step and kept here; they are written
 * once nobody is in that room any more (60 frames), or when the session ends. That is the state the game
 * itself has whenever nobody is in the room. Pure pieces (lv_diff, lv_apply): tests/events_test.c. */
#define LV_MAX     4
#define LV_BYTES   16
#define LV_QUIET   60
typedef struct { int used; uint16_t room; int n; uint16_t off[LV_BYTES]; uint8_t mask[LV_BYTES], val[LV_BYTES]; uint32_t quietSince; } LvPending;
static LvPending s_lv[LV_MAX];
static struct { uint8_t *vm; int room; } s_lvArm;

/* the bytes that differ between before and after (n bytes): offset, changed bits, their new values */
static int lv_diff(const uint8_t *before, const uint8_t *after, int n, uint16_t *off, uint8_t *mask, uint8_t *val, int max)
{
    int i, k = 0;
    for (i = 0; i < n; i++) {
        uint8_t m = (uint8_t)(before[i] ^ after[i]);
        if (!m) continue;
        if (k >= max) return -1;
        off[k] = (uint16_t)i; mask[k] = m; val[k] = (uint8_t)(after[i] & m); k++;
    }
    return k;
}
static void lv_apply(uint8_t *bits, int n, const uint16_t *off, const uint8_t *mask, const uint8_t *val, int k)
{
    int i;
    for (i = 0; i < k; i++) if (off[i] < n) bits[off[i]] = (uint8_t)((bits[off[i]] & ~mask[i]) | (val[i] & mask[i]));
}

static uint8_t *flag_bits(void)
{
    uint8_t *buf = RF4V(uint8_t *, RVA_g_gameFlagsBuffer);
    return buf ? *(uint8_t **)(buf + 8) : NULL;
}

static int others_on_room(int room)
{
    int i, me = mp_player_index();
    for (i = 0; i < 4; i++) if (i != me && mp_player_room(i) == room) return 1;
    return 0;
}

static void lv_write(LvPending *p, const char *why)
{
    uint8_t *bits = flag_bits();
    if (bits) {
        lv_apply(bits, 832, p->off, p->mask, p->val, p->n);
        mp_log("events: room %u's leave-scene flag resets written (%s)", p->room, why);
    }
    p->used = 0;
}

/* the leave scene's first step (it runs to its RET in it: SetFlagBit never waits) */
static char leave_step(uint8_t *vm, unsigned int delta)
{
    static uint8_t before[832];
    uint8_t *bits = flag_bits();
    uint16_t off[LV_BYTES]; uint8_t mask[LV_BYTES], val[LV_BYTES];
    int room = s_lvArm.room, n, i, j;
    char r;
    s_lvArm.vm = NULL;
    if (!bits) return s_origStep(vm, delta);
    memcpy(before, bits, sizeof before);
    r = s_origStep(vm, delta);
    n = lv_diff(before, bits, 832, off, mask, val, LV_BYTES);
    if (n <= 0) return r;
    memcpy(bits, before, sizeof before);              /* taken back: the room keeps its levers */
    for (i = 0; i < LV_MAX && !(s_lv[i].used && s_lv[i].room == room); i++) {}
    if (i == LV_MAX) for (i = 0; i < LV_MAX && s_lv[i].used; i++) {}
    if (i == LV_MAX) { lv_write(&s_lv[0], "pending list full"); i = 0; }
    if (!s_lv[i].used) { memset(&s_lv[i], 0, sizeof s_lv[i]); s_lv[i].used = 1; s_lv[i].room = (uint16_t)room; }
    for (j = 0; j < n; j++) {                         /* merged by byte: a later write of the same bits wins */
        int k;
        for (k = 0; k < s_lv[i].n && s_lv[i].off[k] != off[j]; k++) {}
        if (k == s_lv[i].n) { if (k >= LV_BYTES) continue; s_lv[i].n++; s_lv[i].off[k] = off[j]; s_lv[i].mask[k] = 0; s_lv[i].val[k] = 0; }
        s_lv[i].mask[k] |= mask[j];
        s_lv[i].val[k] = (uint8_t)((s_lv[i].val[k] & ~mask[j]) | val[j]);
    }
    s_lv[i].quietSince = 0;
    mp_log("events: left room %d while another player is in it: its leave scene's flag resets (%d byte(s)) wait until the room is empty", room, n);
    return r;
}

static void tick_leave(void)
{
    int i, mine = mp_player_room(mp_player_index());
    for (i = 0; i < LV_MAX; i++) {
        LvPending *p = &s_lv[i];
        if (!p->used) continue;
        if (!others()) {                              /* alone now: nobody else can be in that room */
            if (mine >= 0 && mine != p->room) lv_write(p, "the session ended"); else p->used = 0;
            continue;
        }
        if (mine == p->room || others_on_room(p->room)) { p->quietSince = 0; continue; }
        if (!p->quietSince) { p->quietSince = now() | 1; continue; }
        if (elapsed(p->quietSince, LV_QUIET)) lv_write(p, "nobody is in that room any more");
    }
}

/* ------------------------------------------------------------------ the gate */

/* A refused map setup scene (types 6 / 15) waits in s_def (up to DEF_MAX at once: a refused type 6 and a
 * refused type 15 of one arrival both run later) and asks again while another player holds it. */
static void defer_scene(const EvClass *c)
{
    int i, freeI = -1, oldI = -1;
    int bossIntro = (c->policy == POL_DEFER || c->box) && s_started.slot
                 && (scene_flags(s_started.slot, c->id, (uint32_t)c->pc) & SC_BOSS);
    char k[64];
    if (c->policy != POL_DEFER) return;
    for (i = 0; i < DEF_MAX; i++) {
        if (s_def[i].on && s_def[i].c.id == c->id) {
            s_def[i].next = now() + DEFER_RETRY;
            s_def[i].bossIntro |= bossIntro;
            return;
        }   /* already waiting */
        if (!s_def[i].on) { if (freeI < 0) freeI = i; }
        else if (oldI < 0 || (int32_t)(s_def[i].t - s_def[oldI].t) < 0) oldI = i;
    }
    if (freeI < 0) {
        i = oldI;
        mp_log("events: deferred scene list full; %s no longer waits", key_name(s_def[i].c.id, k, sizeof k));
        if (s_def[i].granted) release_now(s_def[i].c.key);
    } else i = freeI;
    memset(&s_def[i], 0, sizeof s_def[i]);
    s_def[i].on = 1; s_def[i].c = *c; s_def[i].room = RF4V(uint16_t, RVA_g_currentRoomId);
    s_def[i].t = now(); s_def[i].next = now() + DEFER_RETRY;
    s_def[i].bossIntro = bossIntro;
}

/* ------------------------------------------------------------------ one-shot game events
 * (DESIGN.md section 13, "One-shot triggers"). Four game events start a scene once and never come back by
 * themselves (g_npcAiEventKindDispatchTable_34 +0x4DB680, 8 B per kind, handler(ctx = g_currentSceneContext,
 * entry = the queue head); NpcAi_TickOneActor calls it at +0x1F3F15 and pops the entry):
 *   18 NpcAi_ProbeMovementFromEventKindByPredicate (+0x1F73F0): the story bank's type 56 + entry byte 2 scene,
 *      queued ONCE by Player_TickConsumeHeldItemAndApplyEffect (+0x173360, the test at +0x173692) as 0x10012
 *      when the player finishes eating in chapter 9 (Clorica's apple pie: bank 211 pc 0x26A4 walks her off and
 *      runs AdvanceStoryProgress(10)); the food is gone before the scene asks;
 *   26 NpcAi_TickEventPriorityCascade (+0x1F2E60): type 68 AreaClearedScene of the story bank (priority 1) or of
 *      the running town event's bank, else the map bank's; queued once by Quest_TickDailyTimersAndQueueEvents
 *      (+0x1FA588) when no monster is left (an edge: g_sceneAuxControlFlags bit 0x800 is cleared with it);
 *   27 NpcAi_TickEventMovementOrFinalize (+0x1F3070): the type 2 scene of a key in the story bank, else the map
 *      bank's; queued once by a defeat (Boss_BeginDefeatSequence +0xA8400; GameEventQueue_PushKind27TwoArg
 *      +0x1EF330) or a crystal (world.c);
 *   28 NpcAi_OnPostCutsceneFade_DispatchFollowupEvent (+0x1F31F0): the warp arrival (type 15) of the event id at
 *      context +66 (mode +57 & 3: 2 story, 1 thrown item, both from the primary bank; 0 the map bank), queued by
 *      Map_OnEnter_QueueMapEvents (+0x1EEB17) while that id is set; it clears +66 and +56 bit 0x40.
 * Their story starts pass NpcAi_CheckSpecialEventCondition at +0x1F740C / +0x1F2E72 / +0x1F3080 / +0x1F336F
 * (story_check_hook). A start refused there (another player's story or town-event token) or blocked by
 * story_check_hook was gone for good: a warp into the intro landed with no scene, an eaten pie left chapter 9
 * stuck (2026-10-21), a story area-cleared scene never ran. one_hook wraps the four slots: an event whose scene
 * was lost is kept (with kind 28's three context fields); this PC asks for the token every ONE_RETRY frames
 * without starting anything (the player plays on), and once it holds the token and the game is idle, puts the
 * event back at the queue head (as tick_defer does): the game starts the scene again, with the synced flags.
 * Dropped after ONE_AGE, when this PC left that room (kinds 26..28), when the chapter moved on (kind 18: a type
 * 57 start in chapter 10 runs Vishnal's scene out of order), when its town event is over, or on a world reset.
 * A refusal because the scene is a step of another player's town event drops it (that is the rule, not a
 * wait). A refused map-bank warp arrival (mode 0) is a deferred map scene (s_def), not kept here. */
#define RVA_EventKindTable  0x4DB680   /* g_npcAiEventKindDispatchTable_34: 34 x handler(ctx, entry) */
typedef char (__fastcall *KindFn)(void *ctx, const uint8_t *entry);
static const struct { int kind; uint32_t rva; } k_oneKinds[] = {
    { 18, 0x1F73F0 },   /* NpcAi_ProbeMovementFromEventKindByPredicate */
    { 26, 0x1F2E60 },   /* NpcAi_TickEventPriorityCascade */
    { 27, 0x1F3070 },   /* NpcAi_TickEventMovementOrFinalize */
    { 28, 0x1F31F0 },   /* NpcAi_OnPostCutsceneFade_DispatchFollowupEvent */
};
#define N_ONEK ((int)(sizeof k_oneKinds / sizeof k_oneKinds[0]))
static KindFn   s_oneOrig[N_ONEK];
static int      s_oneSlots;              /* how many of the four slots are ours */
static int      s_inOne;                 /* the kind being dispatched by one_hook (0 = none) */
static int      s_oneLost, s_oneHolder;  /* ... its scene start was refused or blocked; by whom */
static uint32_t s_oneKey;
static OneKept  s_oneCur;                /* ... the event and its context */

static void one_keep(const OneKept *k, uint32_t key, int holder, const char *why)
{
    int i, freeI = -1, oldI = -1, ch = read_flag(0, 9);   /* REG_MAIN_SCENARIO */
    for (i = 0; i < ONE_MAX; i++)   /* the same event (kept, or queued again and lost again: its age counts on) */
        if (s_one[i].first && s_one[i].kind == k->kind && s_one[i].ev == k->ev) break;
    if (i == ONE_MAX) {
        for (i = 0; i < ONE_MAX; i++) {
            if (!s_one[i].used) { if (freeI < 0 || (s_one[freeI].first && !s_one[i].first)) freeI = i; }
            else if (oldI < 0 || (int32_t)(s_one[i].first - s_one[oldI].first) < 0) oldI = i;
        }
        i = freeI >= 0 ? freeI : oldI;
        if (s_one[i].used && s_one[i].granted) release_now(s_one[i].key);
        memset(&s_one[i], 0, sizeof s_one[i]);
    }
    if (!s_one[i].first || s_one[i].chapter != ch || elapsed(s_one[i].first, ONE_AGE)) {
        s_one[i].first = now() ? now() : 1;   /* not now() | 1: one frame ahead, elapsed() would read it as ancient */
        s_one[i].tries = 0;
    }
    s_one[i].used = 1; s_one[i].kind = k->kind; s_one[i].ev = k->ev;
    s_one[i].c56 = k->c56; s_one[i].c57 = k->c57; s_one[i].c66 = k->c66;
    s_one[i].key = key; s_one[i].holder = holder; s_one[i].chapter = ch;
    s_one[i].room = RF4V(uint16_t, RVA_g_currentRoomId);
    s_one[i].granted = 0; s_one[i].next = now() + ONE_RETRY;
    mp_log("events: game event %d (%08X%08X, chapter %d) %s; kept and queued again once this player holds its token",
           k->kind, (unsigned)(k->ev >> 32), (unsigned)k->ev, ch, why);
}

static char one_hook(int i, void *ctx, const uint8_t *entry)
{
    OneKept prevCur = s_oneCur;
    int prevIn = s_inOne, prevLost = s_oneLost, prevHolder = s_oneHolder;
    uint32_t prevKey = s_oneKey;
    const uint8_t *c = (const uint8_t *)ctx;
    char r;
    memset(&s_oneCur, 0, sizeof s_oneCur);
    s_oneCur.kind = k_oneKinds[i].kind;
    if (entry) memcpy(&s_oneCur.ev, entry, sizeof s_oneCur.ev);
    if (c && s_oneCur.kind == 28) {   /* read before the handler clears them */
        s_oneCur.c56 = c[CTX_POST_FLAGS]; s_oneCur.c57 = c[CTX_POST_MODE];
        memcpy(&s_oneCur.c66, c + CTX_PREV_EVENT, sizeof s_oneCur.c66);
    }
    s_inOne = s_oneCur.kind; s_oneLost = 0; s_oneHolder = -1; s_oneKey = 0;
    r = s_oneOrig[i](ctx, entry);
    if (s_oneLost && s_oneCur.ev) one_keep(&s_oneCur, s_oneKey, s_oneHolder, "lost its scene here");
    s_oneCur = prevCur; s_inOne = prevIn; s_oneLost = prevLost; s_oneHolder = prevHolder; s_oneKey = prevKey;
    return r;
}
static char __fastcall one_w0(void *c, const uint8_t *e) { return one_hook(0, c, e); }
static char __fastcall one_w1(void *c, const uint8_t *e) { return one_hook(1, c, e); }
static char __fastcall one_w2(void *c, const uint8_t *e) { return one_hook(2, c, e); }
static char __fastcall one_w3(void *c, const uint8_t *e) { return one_hook(3, c, e); }
static KindFn const k_oneW[] = { one_w0, one_w1, one_w2, one_w3 };
typedef char onew_count_check[(sizeof k_oneW / sizeof k_oneW[0] == N_ONEK) ? 1 : -1];

/* the scene of a one-shot event was lost here (refused, or blocked by story_check_hook): keep the event */
static void one_lost(uint32_t key, int holder)
{
    if (!s_inOne) return;
    s_oneLost = 1; s_oneKey = key; s_oneHolder = holder;
}

/* ------------------------------------------------------------------ story held by another player
 * NpcAi_CheckSpecialEventCondition (+0x1FEAB0) is the game's "a story event is available now" check.
 * While another player holds the story, a story scene started here could only be refused; the check
 * stayed true (the story had not moved on yet), so the game restarted it on every idle frame, each
 * start parked for the host's answer: a guest stood frozen at a crawl, toasting "Player N is in an
 * event" 919 times (2026-10-21). While the story is someone else's, the check answers false at the
 * event-starting call sites, so nothing starts and the player moves freely; it answers normally once
 * that player's FREE note arrives (or 10 s after a refusal when no note says so). */
#define RVA_NpcAi_CheckSpecialEventCondition 0x1FEAB0
static const uint32_t k_storySites[] = {
    0x1EEC01,   /* Map_OnEnter_QueueMapEvents */
    0x1F2E72,   /* NpcAi_TickEventPriorityCascade */
    0x1F3080,   /* NpcAi_TickEventMovementOrFinalize */
    0x1F336F,   /* NpcAi_OnPostCutsceneFade_DispatchFollowupEvent */
    0x1F3506,   /* NpcAi_EventKind30_ApplyChapterEventMovement */
    0x1F37A9,   /* NpcAi_ConsumeQueuedMovementIfSpecialConditionMet */
    0x1F740C,   /* NpcAi_ProbeMovementFromEventKindByPredicate */
};
static int      s_storyBusy;          /* another player's BUSY note for the story is in force */
static uint32_t s_storyBusyAt, s_storyRefusedAt;
#define STORY_NOTE_MAX   7200         /* a BUSY note older than 2 min no longer blocks (a FREE got lost) */
#define STORY_REFUSE_GAP 600          /* after a refusal with no note: 10 s */
/* Blocked only after a story scene of this PC was actually refused (10 s), not for as long as another player
 * holds the story: answered false then, the check also kept this PC's harmless story scenes from starting at
 * all, so a "you can't leave yet" region (bank 211 type 71 pc 0x1966, map 64: Clorica / Volkanon and a walk
 * back) never ran on a guest while the host's chapter talk (type 72 pc 0x1ABC) held the story, and the guest
 * walked out (2026-10-30). Now such a scene starts, and the gate runs it unlocked (SC_UNSAFE clear); a scene
 * that changes state is refused there, and that refusal stops the restarts for STORY_REFUSE_GAP. */
static int story_blocked(void)
{
    if (!others() || is_held(EVK_STORY)) return 0;
    return s_storyRefusedAt && !elapsed(s_storyRefusedAt, STORY_REFUSE_GAP);
}
static void story_note(int busy)
{
    s_storyBusy = busy;
    s_storyBusyAt = now();
    if (!busy) s_storyRefusedAt = 0;
}
typedef char (__fastcall *StoryCheckFn)(void);
static char __fastcall story_check_hook(void)
{
    static uint32_t lastLog;
    if (story_blocked()) {
        if (!lastLog || elapsed(lastLog, 600)) { lastLog = now(); mp_log("events: the story is another player's right now; no story event starts here"); }
        one_lost(EVK_STORY, -1);   /* inside a one-shot game event: kept (tick_one) */
        return 0;
    }
    return ((StoryCheckFn)RF4(RVA_NpcAi_CheckSpecialEventCondition))();
}

/* holder: the player that has the key, | EV_HOLDER_CHAIN when the scene is a step of that player's town event */
static int holder_chain(int holder) { return holder >= 0 && (holder & EV_HOLDER_CHAIN) != 0; }
static int holder_player(int holder) { return holder >= 0 ? (holder & ~EV_HOLDER_CHAIN) : holder; }

static void request_done_refused(const EvClass *c)
{
    char k[64];
    mp_log("events: %s (%s) refused: no request is active (another player completed it)", key_name(c->id, k, sizeof k), c->why);
    toast("Another player already completed this request.");
}

static void toast_chain(int owner)
{
    char b[96];
    snprintf(b, sizeof b, "This is Player %d's town event: only they can play its steps.", owner + 1);
    toast(b);
}

static void refused(const EvClass *c, int holder)
{
    char k[64];
    int chain = holder_chain(holder);
    holder = holder_player(holder);
    mp_log("events: %s (%s) refused: %s player %d", key_name(c->key, k, sizeof k), c->why,
           chain ? "a step of the town event of" : "held by", holder + 1);
    if (chain) toast_chain(holder); else toast_busy(holder);
    defer_scene(c);
    if (c->key == EVK_STORY) s_storyRefusedAt = now() ? now() : 1;
    if (!chain && c->policy != POL_DEFER) one_lost(c->key, holder);   /* inside a one-shot game event: kept (tick_one) */
}

/* a parked scene whose trigger used an item up, refused: it stays parked (tick_park asks again) */
static void hold_toast(int holder)
{
    char b[96];
    if (holder < 0 || holder > 3) snprintf(b, sizeof b, "Waiting for another player's event to finish (your item is kept).");
    else snprintf(b, sizeof b, "Waiting for Player %d's event to finish (your item is kept).", holder + 1);
    toast(b);
}

/* A fresh scene on vm (state 4, nothing executed yet). Decides run / park / deny. */
static int gate(uint8_t *vm, int site)
{
    EvClass c;
    int res, holder, classified;
    char k[64];
    if (!s_installed || !vm) return V_RUN;
    {   /* a new scene on a vm that ran a gated one: that one is over */
        int i;
        for (i = 0; i < MAX_RUN; i++) if (s_run[i].used && s_run[i].vm == vm) run_end(i);
    }
    {   /* what started here (events_bed_scene) */
        const uint8_t *sl = *(uint8_t *const *)(vm + VM_BANK);
        s_started.vm = vm; s_started.slot = sl; s_started.pc = (int)(*(const uint32_t *)(vm + VM_PC) & 0xFFFF);
        s_started.kind = sl ? *(const int32_t *)(sl + SLOT_KIND) : -1;
        s_started.bank = sl ? *(const int32_t *)(sl + SLOT_INDEX) : -1;
    }
    if (s_every.vm == vm) s_every.vm = NULL;           /* the every-PC scene there is over */
    if (s_park.on && s_park.vm == vm) s_park.on = 0;   /* the parked scene was replaced */
    if (s_bhold.on && s_bhold.vm == vm) s_bhold.on = 0;
    if (s_skip.on && s_skip.vm == vm) { skip_barrier_restore(); s_skip.on = 0; }   /* the skipped scene is over: a new one starts */
    if (s_fes.armVm == vm) s_fes.armVm = NULL;         /* the Volkanon scene that could join the lobby is over */
    if (s_fishVm == vm) s_fishVm = NULL;               /* start_hook arms it again for a FishingCatch scene */
    if (s_lvArm.vm == vm) s_lvArm.vm = NULL;
    if (!others() && !s_trace && !s_skipTest && !s_scriptAudit && !s_deferredBossRestart) return V_RUN;
    classified = classify(vm, &c);
    audit_scene(s_started.slot, &c);
    if (!classified) {
        if (c.leave && others_on_room(c.bank)) { s_lvArm.vm = vm; s_lvArm.room = c.bank; }
        if (c.every) { s_every.vm = vm; s_every.id = c.id; }   /* pay_op: its prince points once */
        if (s_trace) mp_log("events: %s scene kind %d bank %d pc 0x%04X: ungated", site ? "start" : "kick", c.kind, c.bank, c.pc);
        return V_RUN;
    }
    if (others() && s_started.slot && s_started.vm == vm
        && !(scene_flags(s_started.slot, c.id, (uint32_t)c.pc) & (SC_UNSAFE | SC_INCOMPLETE))) {   /* only shows and moves things */
        static uint32_t loggedId[8];
        static int ln;
        int j, seen = 0;
        for (j = 0; j < 8; j++) if (loggedId[j] == c.id) seen = 1;
        if (!seen) {
            loggedId[ln] = c.id; ln = (ln + 1) % 8;
            mp_log("scene: %s only shows and moves things; runs here without the event lock", key_name(c.key, k, sizeof k));
        }
        return V_RUN;
    }
    /* A boss entry that had to wait for another player's scene token is restarted only after that
     * scene finishes. Carry its identity across the restart so the cutscene and SpawnEventActor do not
     * run a second time just because the streamed boss/authority state arrives a few frames later. */
    if (s_deferredBossRestart == c.id) {
        s_deferredBossRestart = 0;
        if (s_skipOk && s_spawnSkipOk) {
            skip_begin(vm, &c, 1);
            mp_log("events: %s: deferred boss entry resumes with its intro and boss spawn suppressed", key_name(c.id, k, sizeof k));
            return V_RUN;
        }
        mp_log("events: %s: deferred boss entry refused because its cutscene/spawn guards are unavailable", key_name(c.id, k, sizeof k));
        return V_DENY;
    }
    if (s_deferredBossRestart) s_deferredBossRestart = 0;
    {   /* every gated scene that starts here, once per scene id per 10 s (villager talks are not gated: not here) */
        static uint32_t lastId[8], lastAt[8];
        static int next;
        int j, seen = 0;
        for (j = 0; j < 8; j++) if (lastId[j] == c.id && !elapsed(lastAt[j], 600)) seen = 1;
        if (!seen && !s_trace) {
            lastId[next] = c.id; lastAt[next] = now(); next = (next + 1) % 8;
            mp_log("scene: %s %s (kind %d bank %d pc 0x%04X, %s)", site ? "starts" : "resumes", key_name(c.key, k, sizeof k),
                   c.kind, c.bank, c.pc, c.why);
        }
    }
    if (s_trace) mp_log("events: %s scene %08X -> %s (%s)%s", site ? "start" : "kick", c.id,
                        key_name(c.key, k, sizeof k), c.why, c.hostOnly ? " host-only" : "");
    /* v4: a boss room's entry scene while another player's fight runs here: no token, no intro */
    if (s_skipOk && (others() || s_skipTest) && boss_intro(vm, &c)) {
        int b = s_skipTest ? 1 : monsters_boss_fight_state();
        s_bossRun.vm = vm; s_bossRun.c = c; s_bossRun.on = 1;   /* runs in full now: watched by tick_skip */
        if (b == 3) { boss_room_cleared(&c); return V_DENY; }
        if (b == 4 && !s_spawnSkipOk) {
            mp_log("events: %s: adopted boss is active but spawn guard is unavailable; entry scene refused", key_name(c.id, k, sizeof k));
            return V_DENY;
        }
        if (b > 0) { skip_begin(vm, &c, b); return V_RUN; }
        if (b < 0) {   /* just arrived: wait (parked) until monsters.c has heard the others' presence */
            s_bhold.on = 1; s_bhold.vm = vm; s_bhold.slot = *(uint8_t **)(vm + VM_BANK);
            s_bhold.pc = *(uint32_t *)(vm + VM_PC); s_bhold.c = c; s_bhold.t = now();
            return V_PARK;
        }
    }
    if (!others()) return V_RUN;
    if (c.lobby) {   /* Volkanon's festival talk: no token; its op 559 joins the festival lobby */
        s_fes.armVm = vm; s_fes.armBank = c.bank;
        return V_RUN;
    }
    /* this PC's own contest (started from the lobby): its rules, rounds and results scenes run here
     * whoever else runs theirs (each player's results scene gives that player's prize) */
    if (s_fes.state == FS_RUN && fes_phase_scene(vm, &c)) {
        if (s_trace) mp_log("events: scene %08X is this PC's festival contest scene: runs", c.id);
        return V_RUN;
    }
    if (c.hostOnly && !mp_is_host()) {
        mp_log("events: %s is the host's (%s); skipped here", key_name(c.id, k, sizeof k), c.why);
        if (c.kind == 1 && relations_hosts_town_event(c.bank)) relations_town_event_refused(c.bank);
        return V_DENY;
    }
    /* a town event's morning step (type 62, game event 23 at 6:00) runs on the PC of the player who owns that
     * event (town events belong to their starter), else on the host as before */
    if (c.morning) {
        int runner = morning_runner(c.bank);
        if (runner != mp_player_index()) {
            mp_log("events: %s (%s) runs on player %d's PC; skipped here", key_name(c.id, k, sizeof k), c.why, runner + 1);
            return V_DENY;
        }
    }
    if (c.qdone && !request_active()) { request_done_refused(&c); return V_DENY; }
    def_drop(c.id);   /* the deferred scene itself (or its natural retrigger) */
    res = acquire_step(c.key, c.id, &holder, c.consume);
    if (res == AQ_GRANTED) { run_add(vm, c.key); return V_RUN; }
    if (res == AQ_DENIED && !c.consume) { refused(&c, holder); return V_DENY; }
    memset(&s_park, 0, sizeof s_park);
    s_park.on = 1; s_park.vm = vm; s_park.slot = *(uint8_t **)(vm + VM_BANK);
    s_park.pc = *(uint32_t *)(vm + VM_PC); s_park.c = c; s_park.t = now();
    s_park.hold = c.consume;   /* its item is gone: refusals keep it parked */
    if (res == AQ_DENIED) {    /* refused at once (the host's own table): waits from now on */
        s_park.holdSince = now() ? now() : 1; s_park.holder = holder_player(holder); s_park.next = now() + HOLD_RETRY;
        mp_log("events: %s (%s) refused (player %d); its trigger used an item up, so it waits", key_name(c.key, k, sizeof k),
               c.why, s_park.holder + 1);
        hold_toast(s_park.holder);
    }
    if (s_inOne) { s_park.one = s_oneCur; s_park.one.used = 1; }   /* refused after the wait: kept (tick_park) */
    return V_PARK;
}

static void park(uint8_t *vm)
{
    *(uint32_t *)(vm + VM_STATE) = 2;
    *(uint32_t *)(vm + VM_WAIT) = PARK_WAIT;
}

/* kick-off sites: NpcAi_StepScriptActionStateMachine(vm, 0) with vm->state = 4 just set */
static char __fastcall kick_hook(uint8_t *vm, unsigned int delta)
{
    if (vm && vm_state(vm) == 4) {
        int v = gate(vm, 0);
        if (v == V_PARK) { park(vm); return 2; }
        if (v == V_DENY) vm[VM_REPLAY] = 1;   /* the first step runs END: the scene is over at once */
        else if (vm == s_lvArm.vm) return leave_step(vm, delta);
    }
    return s_origStep(vm, delta);
}

/* every NpcAi_StartEventScriptAtPc call: gate the step_now = 0 starts (unstepped until the next frame) */
static char __fastcall start_hook(uint8_t *ctx, int slot, unsigned int pc, int stepNow)
{
    char r = s_origStart(ctx, slot, pc, stepNow);
    uint8_t *vm, *bank;
    if ((stepNow & 0xFF) || !ctx || !(vm = *(uint8_t **)(ctx + CTX_VM))) return r;
    if (vm_state(vm) == 4 && *(uint32_t *)(vm + VM_PC) == pc && *(uint32_t *)(vm + VM_STACK_TOP) == 0
        && *(uint32_t *)(vm + VM_WAIT) == 0) {
        int v = gate(vm, 1);
        if (v == V_PARK) park(vm);
        else if (v == V_DENY) vm[VM_REPLAY] = 1;   /* the per-frame step runs END first */
        /* the global FishingCatch scene (type 9; Fishing_ProcessCatch's start at +0x1F3B5D): fes_var_read_hook */
        else if ((bank = *(uint8_t **)(vm + VM_BANK)) != NULL && *(const int32_t *)(bank + SLOT_KIND) == 0
                 && bank_has(bank, 9, pc, NULL))
            s_fishVm = vm;
    }
    return r;
}

/* ------------------------------------------------------------------ tick pieces */

static void tick_park(void)
{
    int res, holder;
    uint8_t *vm = s_park.vm;
    if (!s_park.on) return;
    if (!vm || vm_state(vm) != 2 || *(uint8_t **)(vm + VM_BANK) != s_park.slot
        || *(uint32_t *)(vm + VM_PC) != s_park.pc) {   /* torn down under us (world unload, reset) */
        mp_log("events: parked scene %08X went away", s_park.c.id);
        s_park.on = 0;
        return;
    }
    *(uint32_t *)(vm + VM_WAIT) = PARK_WAIT;
    if (s_park.holdSince) {   /* a scene whose trigger used an item up, refused before: asks again now and then */
        if (!others() || elapsed(s_park.holdSince, HOLD_MAX)) {
            /* never ended unrun (its item is gone): after 10 min it runs (fail open, as without a host) */
            mp_log("events: parked scene %08X %s; it runs now", s_park.c.id,
                   others() ? "waited 10 min for its token" : "waited for a session that ended");
            s_park.on = 0;
            *(uint32_t *)(vm + VM_WAIT) = 0;
            return;
        }
        if (s_lastToast && !elapsed(s_lastToast, TOAST_GAP)) {} else hold_toast(s_park.holder);
        if (!due(s_park.next) || req_busy(s_park.c.key)) return;
    }
    res = acquire_step(s_park.c.key, s_park.c.id, &holder, s_park.c.consume);
    if (res == AQ_WAIT) return;
    if (res == AQ_DENIED && s_park.hold) {
        if (!s_park.holdSince) {
            s_park.holdSince = now() ? now() : 1;
            mp_log("events: parked scene %08X (%s) refused (player %d); its trigger used an item up, so it waits",
                   s_park.c.id, s_park.c.why, holder_player(holder) + 1);
        }
        s_park.holder = holder_player(holder);
        s_park.next = now() + HOLD_RETRY;
        return;
    }
    s_park.on = 0;
    if (res == AQ_GRANTED && s_park.c.qdone && !request_active()) {   /* completed by the player that held the token */
        request_done_refused(&s_park.c);
        release_now(s_park.c.key);
        vm[VM_REPLAY] = 1;
    } else if (res == AQ_GRANTED) {
        if (s_park.holdSince) mp_log("events: parked scene %08X got its token; it runs now", s_park.c.id);
        run_add(vm, s_park.c.key);
    } else {
        refused(&s_park.c, holder);
        vm[VM_REPLAY] = 1;
        /* a one-shot game event's scene, refused after waiting for the host: the event is kept */
        if (s_park.one.used && !holder_chain(holder) && s_park.c.policy != POL_DEFER)
            one_keep(&s_park.one, s_park.c.key, holder_player(holder), "lost its scene after waiting for the host");
    }
    *(uint32_t *)(vm + VM_WAIT) = 0;   /* next per-frame step: state 2 -> 4, runs (or ENDs) */
}

/* v4: a boss-room entry scene parked until monsters.c knows whether another player's fight runs here */
static void tick_bhold(void)
{
    uint8_t *vm = s_bhold.vm;
    int b;
    if (!s_bhold.on) return;
    if (!vm || vm_state(vm) != 2 || *(uint8_t **)(vm + VM_BANK) != s_bhold.slot || *(uint32_t *)(vm + VM_PC) != s_bhold.pc) {
        mp_log("events: held boss-room scene %08X went away", s_bhold.c.id);
        s_bhold.on = 0;
        return;
    }
    *(uint32_t *)(vm + VM_WAIT) = PARK_WAIT;
    b = monsters_boss_fight_state();
    if (b == 3) {
        s_bhold.on = 0;
        boss_room_cleared(&s_bhold.c);
        vm[VM_REPLAY] = 1;                               /* the next per-frame step runs END */
        *(uint32_t *)(vm + VM_WAIT) = 0;
        return;
    }
    if (b > 0) {
        s_bhold.on = 0;
        skip_begin(vm, &s_bhold.c, b);
        *(uint32_t *)(vm + VM_WAIT) = 0;                 /* next per-frame step: state 2 -> 4, runs */
        return;
    }
    if (b < 0 && !elapsed(s_bhold.t, BHOLD_MAX)) return;
    /* nobody fights here: the scene is gated as before (the token decides, parked meanwhile) */
    s_bhold.on = 0;
    if (!others()) { *(uint32_t *)(vm + VM_WAIT) = 0; return; }
    memset(&s_park, 0, sizeof s_park);
    s_park.on = 1; s_park.vm = vm; s_park.slot = s_bhold.slot; s_park.pc = s_bhold.pc; s_park.c = s_bhold.c; s_park.t = now();
}

/* A skipped intro that stays on one statement for 90 frames waits on something the skip does not
 * cover (an op not in k_skipOps, e.g. a wait on this PC's own boss, which is a mirror here and never
 * finishes its animation): it is ended (END as the next step, repeated every 30 frames while it still
 * sits there, since an END inside a CALL only returns from it), and the statement is logged so the op
 * can be added. A late joiner was frozen until the boss died or the first player left (2026-10-21). */
#define SKIP_STUCK  90
static void tick_skip(void)
{
    uint8_t *vm = s_skip.vm;
    uint32_t pc;
    /* a boss intro that ran in full, and meanwhile the fight became another player's (this PC's boss
     * was bound as a mirror of it): from now on it runs as a skipped intro */
    if (s_bossRun.on && !s_skip.on) {
        uint8_t *bv = s_bossRun.vm;
        if (!bv || vm_state(bv) == 1 || vm_state(bv) == 5) s_bossRun.on = 0;
        else if (monsters_boss_fight_state() == 1) {
            s_bossRun.on = 0;
            skip_begin(bv, &s_bossRun.c, 1);
            vm = s_skip.vm;
        }
    }
    if (!s_skip.on) return;
    if (!vm || vm_state(vm) == 1 || vm_state(vm) == 5) {
        mp_log("events: skipped intro %08X finished", s_skip.id);
        skip_barrier_restore();
        s_skip.on = 0;
        return;
    }
    pc = *(uint32_t *)(vm + VM_PC);
    if (pc != s_skip.pc) { s_skip.pc = pc; s_skip.pcAt = now(); return; }
    if (!elapsed(s_skip.pcAt, SKIP_STUCK + 30 * s_skip.kicks)) return;
    s_skip.kicks++;
    mp_log("events: skipped intro %08X stuck at pc 0x%04X (state %d) for %u frames; ended", s_skip.id, pc & 0xFFFF,
           vm_state(vm), (unsigned)(SKIP_STUCK + 30 * (s_skip.kicks - 1)));
    vm[VM_REPLAY] = 1;
    *(uint32_t *)(vm + VM_WAIT) = 0;
}

/* the game would pop a game event now: no scene, vm idle, nothing queued */
static int scene_idle(void)
{
    uint8_t *ctx = ctx_block(), *vm = *(uint8_t **)(ctx + CTX_VM);
    if (RF4V(void *, RVA_g_currentScene)) return 0;
    if (*(uint32_t *)(ctx + CTX_CONTROL) & 0x300200u) return 0;
    if (vm && vm_state(vm) != 1) return 0;
    if (*(uint16_t *)RF4(RVA_g_gameEventQueue)) return 0;
    return RF4V(void *, RVA_g_gameMainTask) && !(RF4V(uint32_t, RVA_g_globalGameStateFlags) & 0x401000u);
}

/* A refused map-bank setup scene (types 6 / 15): ask again now and then; once the token is ours
 * and this PC is still on that map, run it through game event 14 (as a walk-in box does). */
static void tick_defer(void)
{
    int i, res, holder;
    uint8_t *ctx, *scene, *tail;
    for (i = 0; i < DEF_MAX; i++) {
        DefScene *d = &s_def[i];
        if (!d->on) continue;
        if (RF4V(uint16_t, RVA_g_currentRoomId) != d->room || elapsed(d->t, DEFER_GIVEUP) || !others()) {
            if (elapsed(d->t, DEFER_GIVEUP)) mp_log("events: deferred scene %08X waited 10 min; dropped", d->c.id);
            if (d->granted) release_now(d->c.key);
            d->on = 0;
            continue;
        }
        if (!d->granted) {
            /* a parked scene (or another waiter's request) owns the request slot */
            if (s_park.on || !due(d->next) || req_busy(d->c.key)) continue;
            res = acquire_step(d->c.key, d->c.id, &holder, 0);
            if (res == AQ_WAIT) continue;
            if (res == AQ_DENIED) { d->next = now() + DEFER_RETRY; continue; }   /* still held: ask again */
            d->granted = 1; d->grantAt = now();
        }
        if (elapsed(d->grantAt, GRANT_UNUSED + DEFER_RETRY)) {   /* could not start it: hand the token back */
            release_now(d->c.key);
            d->on = 0;
            continue;
        }
        if (!scene_idle()) continue;
        ctx = ctx_block();
        if (!(scene = *(uint8_t **)(ctx + CTX_SCENE)) || !(tail = *(uint8_t **)(scene + SCENE_TAIL_SLOT))) continue;
        if (*(int32_t *)(tail + SLOT_INDEX) != d->c.bank || !tail[SLOT_LOADED])
            if (!((LoadBankFn)RF4(RVA_MycfBankSlot_LoadBank))(tail, (unsigned)d->c.bank)) { d->on = 0; release_now(d->c.key); continue; }
        *(uint32_t *)(ctx + CTX_PENDING_PC) = (uint32_t)d->c.pc;
        *(uint32_t *)(ctx + CTX_AUX) |= 1;
        *(uint64_t *)RF4(RVA_g_gameEventQueue) = GE_RUN_PENDING_PC;
        if (d->bossIntro) s_deferredBossRestart = d->c.id;
        mp_log("events: deferred scene %08X restarted", d->c.id);
        d->on = 0;   /* the kick-off at +0x1F512D finds the token held and runs it */
        {            /* handed back unless the scene starts (run_add clears relAt) */
            int h = held_find(d->c.key);
            if (h >= 0) s_held[h].relAt = (now() + GRANT_UNUSED) | 1;
        }
        return;      /* one restart per frame: game event 14 runs one pending pc */
    }
}

/* the town event of bank b is still reserved or running here */
static int subev_current(int b)
{
    return read_flag(GF_REG_SUBEV_NOW, 9) == b || read_flag(GF_REG_SUBEV_RSV, 9) == b;
}

/* kept one-shot game events (one_hook): ask for the token, then queue the event again when the game is idle */
static void tick_one(void)
{
    int i, res, holder;
    for (i = 0; i < ONE_MAX; i++) {
        OneKept *k = &s_one[i];
        const char *drop = NULL;
        if (!k->used) continue;
        if (elapsed(k->first, ONE_AGE)) drop = "waited 10 min";
        else if (k->kind == 18 && read_flag(0, 9) != k->chapter) drop = "the chapter moved on";
        else if (k->kind != 18 && RF4V(uint16_t, RVA_g_currentRoomId) != k->room) drop = "this player left that room";
        else if ((k->key & 0xF0000000u) == 0x60000000u && !subev_current((int)(k->key & 0xFFF))) drop = "its town event is over";
        if (drop) {
            mp_log("events: kept game event %d dropped (%s)", k->kind, drop);
            if (k->granted && others()) release_now(k->key);
            k->used = 0;
            continue;
        }
        if (!due(k->next)) continue;
        if (!k->granted) {
            if (others()) {
                if (s_park.on || req_busy(k->key)) continue;
                res = acquire_step(k->key, 0, &holder, 0);
                if (res == AQ_WAIT) continue;
                if (res == AQ_DENIED) {
                    if (holder_chain(holder)) {   /* a step of another player's town event: by rule, not a wait */
                        mp_log("events: kept game event %d dropped (a step of player %d's town event)", k->kind, holder_player(holder) + 1);
                        k->used = 0;
                        continue;
                    }
                    k->holder = holder_player(holder);
                    k->next = now() + ONE_RETRY;
                    continue;
                }
            }
            k->granted = 1; k->grantAt = now();   /* alone: nothing to wait for */
        }
        if (elapsed(k->grantAt, GRANT_UNUSED + ONE_RETRY)) {   /* the game never got idle: hand it back, ask again */
            if (others()) release_now(k->key);
            k->granted = 0; k->next = now() + ONE_RETRY;
            continue;
        }
        if (!scene_idle()) continue;
        if (k->kind == 28) {   /* game event 28 reads its follow-up from the scene context, not from its entry */
            uint8_t *ctx = ctx_block();
            ctx[CTX_POST_FLAGS] |= (uint8_t)(k->c56 & 0x40);
            ctx[CTX_POST_MODE] = (uint8_t)((ctx[CTX_POST_MODE] & ~3) | (k->c57 & 3));
            memcpy(ctx + CTX_PREV_EVENT, &k->c66, sizeof k->c66);
        }
        *(uint64_t *)RF4(RVA_g_gameEventQueue) = k->ev;
        k->tries++;
        mp_log("events: kept game event %d queued again (try %d)", k->kind, k->tries);
        if (others()) {   /* handed back unless its scene starts (run_add clears relAt) */
            int h = held_find(k->key);
            if (h >= 0) s_held[h].relAt = (now() + GRANT_UNUSED) | 1;
        }
        k->used = 0;   /* one_hook keeps it again if this start is lost too */
        return;        /* one per frame: the queue head is taken now */
    }
}

/* A guest that owns the running town event runs its morning step (type 62): the game queues game event 23
 * (NpcAi_ProbeMovementFromEventKind62_GatedByCurrentRequestor +0x1F2B50, {u16 23}) only from the host's
 * Day_OnAdvance work (NpcAi_PerFrameTick +0x1F04F7, while FLG_EVERY_MORNING_EXEC is set), so the owner queues
 * it itself on its new day (tick_guest_morning); the host skips its own (gate, morning_runner). */
#define GE_SUBEV_MORNING 23
static void tick_morning(void)
{
    if (!s_morning.due) return;
    if (elapsed(s_morning.at, 60 * 300) || !others() || !s_chainView.bank || s_chainView.owner != mp_player_index()) {
        s_morning.due = 0;
        return;
    }
    if (!scene_idle()) return;
    s_morning.due = 0;
    *(uint64_t *)RF4(RVA_g_gameEventQueue) = GE_SUBEV_MORNING;
    mp_log("events: this player's town event (bank %d): its morning step queued here", s_chainView.bank);
}

/* ---- every-PC scenes pay once (host_pay_once): ops 640 AddPrincePoints (Script_AddPrincePoints +0x21DFD0) and
 * 642 AddTourists (Script_AddTourists +0x21E070) in the defeat / area-cleared scene running here (s_every).
 * The first call asks the host and answers "not done" (1: Script_VMStep calls the op again next frame);
 * the answer runs the op or skips it (0: done, the VM pops its argument as for any op). */
#define OP_ADD_PP   640
#define OP_ADD_TOUR 642
static const struct { uint16_t op; uint32_t rva; } k_payOps[] = { { OP_ADD_PP, 0x21DFD0 }, { OP_ADD_TOUR, 0x21E070 } };
static OpFn s_payOrig[2];
enum { PS_IDLE, PS_WAIT, PS_DONE };
static struct { int state; uint8_t seq; uint32_t id; int op; uint32_t t; int pay; } s_pay;

static char pay_op(int i, void *ctx, uint8_t *vm)
{
    int op = k_payOps[i].op;
    if (!vm || vm != s_every.vm || !others()) return s_payOrig[i](ctx, vm);
    if (s_pay.state != PS_IDLE && (s_pay.id != s_every.id || s_pay.op != op)) s_pay.state = PS_IDLE;   /* an old question */
    if (s_pay.state == PS_DONE) {
        s_pay.state = PS_IDLE;
        if (s_pay.pay) return s_payOrig[i](ctx, vm);
        mp_log("events: scene %08X op %d skipped here (another player's copy paid it)", s_every.id, op);
        return 0;
    }
    if (s_pay.state == PS_WAIT) {
        if (!elapsed(s_pay.t, PAY_WAIT)) return 1;
        s_pay.state = PS_IDLE;
        mp_log("events: scene %08X op %d: no answer from the host; paid here", s_every.id, op);
        return s_payOrig[i](ctx, vm);
    }
    if (mp_is_host()) {
        if (host_pay_once(s_every.id, op)) return s_payOrig[i](ctx, vm);
        mp_log("events: scene %08X op %d skipped here (another player's copy paid it)", s_every.id, op);
        return 0;
    }
    {
        MsgEvent m;
        s_pay.state = PS_WAIT; s_pay.seq++; s_pay.id = s_every.id; s_pay.op = op; s_pay.t = now();
        m.type = M_EVENT; m.seq = s_pay.seq; m.op = EV_PAYONCE; m.key = s_every.id; m.id = (uint32_t)s_pay.seq << 16 | (uint32_t)op;
        mp_lock_send(0, &m, sizeof m);
    }
    return 1;
}
static char __fastcall pay_w0(void *c, uint8_t *v) { return pay_op(0, c, v); }
static char __fastcall pay_w1(void *c, uint8_t *v) { return pay_op(1, c, v); }

static void pay_on_answer(uint32_t id, uint32_t seqOp, int pay)
{
    if (s_pay.state == PS_WAIT && s_pay.id == id && ((uint32_t)s_pay.seq << 16 | (uint32_t)s_pay.op) == seqOp) {
        s_pay.state = PS_DONE; s_pay.pay = pay;
    }
}

static void tick_running(void)
{
    int i;
    /* over = its VM is idle (or halted) and no scene object is up (a festival contest the scene
     * spawned keeps g_currentScene set until its teardown, so the token covers the contest too) */
    for (i = 0; i < MAX_RUN; i++)
        if (s_run[i].used && (!s_run[i].vm || vm_state(s_run[i].vm) == 1 || vm_state(s_run[i].vm) == 5)
            && !RF4V(void *, RVA_g_currentScene))
            run_end(i);
    for (i = 0; i < MAX_HELD; i++)
        if (s_held[i].used && s_held[i].relAt && due(s_held[i].relAt)) {
            int k, busy = 0;
            for (k = 0; k < MAX_RUN; k++) if (s_run[k].used && s_run[k].key == s_held[i].key) busy = 1;
            if (s_park.on && s_park.c.key == s_held[i].key) busy = 1;
            if (busy) s_held[i].relAt = 0; else release_now(s_held[i].key);
        }
}

static void tick_host(void)
{
    int i;
    for (i = 0; i < 8; i++)
        if (s_replies[i].used && due(s_replies[i].at)) {
            s_replies[i].used = 0;
            mp_lock_send(s_replies[i].peer, &s_replies[i].r, sizeof s_replies[i].r);
        }
    for (i = 0; i < MAX_TOK; i++)
        if (s_tok[i].used && s_tok[i].owner >= 0 && !s_tok[i].noted && elapsed(s_tok[i].since, NOTE_AFTER)) {
            s_tok[i].noted = 1;
            host_broadcast_note(EVN_BUSY, s_tok[i].owner, s_tok[i].key, s_tok[i].id);
        }
    tick_chain();
}

static void tick_test(void)
{
    if (!test_on() || !RF4V(void *, RVA_g_gameFlagsBuffer)) return;
    if (!s_testArmed) {
        s_testArmed = 1; s_testStart = now();
        mp_log("events test: player 3 holds %s%s%s%s for %u frames", (s_testBusy & TB_STORY) ? "story " : "",
               (s_testBusy & TB_SUBEV) ? "town-events " : "", (s_testBusy & TB_SCENE) ? "map-scenes " : "",
               s_testKey ? "key " : "", s_testFrames);
        s_busyMask |= 8;
    } else if (s_testArmed == 1 && s_testFrames && elapsed(s_testStart, s_testFrames)) {
        s_testArmed = 2;
        s_busyMask &= (uint8_t)~8;
        mp_log("events test: player 3 left its events");
    }
}

/* ------------------------------------------------------------------ messages, tick, lifecycle */

int events_on_message(int peer, const uint8_t *msg, int len)
{
    if (len < 1) return 0;
    switch (msg[0]) {
    case M_EVENT:
        if (mp_is_host() && peer > 0 && len >= (int)sizeof(MsgEvent)) {
            const MsgEvent *m = (const MsgEvent *)msg;
            if (m->op == EV_RELEASE) host_release(peer, m->key);
            else if (m->op == EV_FES_JOIN) {
                int h;
                if (peer < 4 && !host_fes_join(peer, (uint16_t)(m->id & 0xFFFF), (int)(m->id >> 16), &h)) {
                    mp_log("events: player %d's festival contest refused (player %d's runs)", peer + 1, h + 1);
                    lobby_send_to(peer, EVN_FES_REFUSED, h, (uint32_t)peer);
                }
            } else if (m->op == EV_FES_LEAVE || m->op == EV_FES_DONE) {
                if (peer < 4) host_fes_leave(peer);
            } else if (m->op == EV_CHAIN_RELEASE) {
                if (peer < 4 && m->key == EVK_SUBEV(s_chain.bank)) host_chain_release(peer, "its owner gave it up");
            } else if (m->op == EV_PAYONCE) {
                MsgEventNote n;
                n.type = M_EVENTNOTE; n.op = EVN_PAYONCE; n.player = (uint8_t)host_pay_once(m->key, (int)(m->id & 0xFFFF));
                n.key = m->key; n.id = m->id;
                if (!n.player) mp_log("events: player %d's copy of scene %08X: op %u already paid", peer + 1, m->key, m->id & 0xFFFF);
                mp_lock_send(peer, &n, sizeof n);
            } else if (m->op == EV_ACQUIRE || m->op == EV_ACQUIRE_ONESHOT) {
                int h; uint32_t d;
                int g = host_acquire(peer, m->key, m->id, m->op == EV_ACQUIRE_ONESHOT, &h, &d);
                host_send_reply(peer, m->seq, m->key, g, h, g ? d : 0);
            }
        }
        return 1;
    case M_EVENTREPLY:
        if (!mp_is_host() && len >= (int)sizeof(MsgEventReply)) {
            const MsgEventReply *r = (const MsgEventReply *)msg;
            on_reply(r->seq, r->key, r->granted, r->holder == 0xFF ? -1 : r->holder);
        }
        return 1;
    case M_EVENTNOTE:
        if (!mp_is_host() && len >= (int)sizeof(MsgEventNote)) {
            const MsgEventNote *n = (const MsgEventNote *)msg;
            char k[64];
            if (n->op == EVN_FES_LOBBY || n->op == EVN_FES_GO || n->op == EVN_FES_REFUSED) {
                fes_on_note(n->op, n->player, n->id);
                return 1;
            }
            if (n->op == EVN_CHAIN) { chain_view((int)(n->id & 0x1FF), n->player < 4 ? n->player : -1); return 1; }
            if (n->op == EVN_PAYONCE) { pay_on_answer(n->key, n->id, n->player != 0); return 1; }
            if (n->player < 4) {
                if (n->key == EVK_STORY && n->player != (uint8_t)mp_player_index()) story_note(n->op == EVN_BUSY);
                if (n->op == EVN_BUSY) {
                    s_busyMask |= (uint8_t)(1u << n->player);
                    mp_log("events: player %d is in %s", n->player + 1, key_name(n->key, k, sizeof k));
                    if (mp_session_running()) toast_busy(n->player);
                } else s_busyMask &= (uint8_t)~(1u << n->player);
            }
        }
        return 1;
    }
    return 0;
}

/* Zone-2 flag 99 (bit 4195) is "this player is sealed in the fight of the room it stands in": a boss room's
 * entry scene sets it (SetFlagBit(99, 1)), only that room's MapLeaveScene (type 7: GetFlagBit(99) ->
 * SetFlagBit(99, 0)) and MonsterDefeatedScene clear it; Map_OnEnter_QueueMapEvents (+0x1EE7C0) does not.
 * Left set in any other room (a faint warp out of a fight, a leave scene another player held, a skipped
 * intro), it is saved, and every flag-99 barrier (MOBJ 48, f13 = 99) of the next boss room stands at once:
 * MAP_DUNG_B11 stayed sealed with no Chimera, also after a reload (2026-10-29). So: the flag belongs to the
 * room where it was raised. Set in a loaded world (no game saves inside a fight) or still set on another
 * room, it is cleared here. */
static struct { int on, prev; uint16_t room, setRoom; } s_f99;
static void tick_barrier99(void)
{
    uint16_t room;
    int cur;
    if (!mp_world_ready() || !RF4V(void *, RVA_g_gameFlagsBuffer)) { s_f99.on = 0; return; }
    if (s_skipBarrierOpen) return;   /* the late-join walk holds it open; skip_barrier_restore puts it back */
    room = RF4V(uint16_t, RVA_g_currentRoomId);
    cur = read_flag(4195, 1);
    if (!s_f99.on) {
        if (mp_local_scene(1)) return;   /* wait for the field */
        s_f99.on = 1; s_f99.room = room; s_f99.setRoom = 0xFFFF;
        if (cur) {
            write_flag(4195, 1, 0); cur = 0;
            mp_log("events: cleared this player's boss barrier flag (zone-2 flag 99) left set in the loaded world (room %u)", room);
        }
        {   /* the per-PC "a fight / date / town-event fight runs here" flags (state_regions.h): scenes set them and
             * Map_OnEnter_QueueMapEvents (+0x1EE7F3..+0x1EE81C) clears them on a map entry, the first one not while
             * g_globalGameStateFlags 0x800000 is set. No such scene runs in a world just loaded; a save made before
             * the next map entry would keep them (no gates appear, the rematch boxes never fire) */
            static const struct { int bit; const char *name; } k_entryFlags[] = {
                { 334, "FLG_QUEST_GEN_STOP" }, { 1041, "FLG_DATE_EVENT_EXEC" },
                { 1044, "FLG_BOSS_BATTLE_NOW" }, { 1676, "FLG_SUBEV_ALL_DEEAT" },
            };
            int k;
            for (k = 0; k < (int)(sizeof k_entryFlags / sizeof k_entryFlags[0]); k++)
                if (read_flag(k_entryFlags[k].bit, 1)) {
                    write_flag(k_entryFlags[k].bit, 1, 0);
                    mp_log("events: cleared %s (bit %d) left set in the loaded world", k_entryFlags[k].name, k_entryFlags[k].bit);
                }
        }
        s_f99.prev = cur;
        return;
    }
    if (cur && !s_f99.prev) s_f99.setRoom = room;
    if (room != s_f99.room) {
        if (cur && s_f99.setRoom != room) {
            write_flag(4195, 1, 0); cur = 0;
            mp_log("events: cleared this player's boss barrier flag (zone-2 flag 99): raised on room %d, now on room %u",
                   s_f99.setRoom == 0xFFFF ? -1 : (int)s_f99.setRoom, room);
        }
        s_f99.room = room;
    }
    s_f99.prev = cur;
}

void events_tick(void)
{
    if (!s_installed) return;
    {   /* a bank edited in place (same buffer, same size) is scanned again within SCAN_CACHE_LIFE frames */
        static uint32_t cacheAt;
        if (!cacheAt || elapsed(cacheAt, SCAN_CACHE_LIFE)) { memset(s_scanCache, 0, sizeof s_scanCache); cacheAt = now() | 1; }
    }
    tick_barrier99();
    tick_busy_since();
    if (mp_is_host()) tick_test();
    if (s_selfReply.used && due(s_selfReply.at)) {
        s_selfReply.used = 0;
        on_reply(s_selfReply.seq, s_selfReply.key, s_selfReply.granted, s_selfReply.holder);
    }
    if (s_req.state == RQ_DONE && elapsed(s_req.t, GRANT_UNUSED)) {   /* nobody picked it up */
        if (s_req.granted && !is_held(s_req.key)) { hold(s_req.key); release_now(s_req.key); }
        s_req.state = RQ_IDLE;
    }
    tick_bhold();
    tick_skip();
    tick_park();
    tick_running();
    tick_defer();
    tick_one();
    tick_morning();
    tick_fes();
    tick_guest_morning();
    tick_fish_read();
    tick_leave();
    if (mp_is_host()) { tick_host(); tick_lobby(); }
}

void events_player_left(int peer)
{
    int i;
    if (!mp_is_host() || peer <= 0) return;
    for (i = 0; i < MAX_TOK; i++)
        if (s_tok[i].used && s_tok[i].owner == peer) {
            char k[64];
            mp_log("events: player %d left holding %s; freed", peer + 1, key_name(s_tok[i].key, k, sizeof k));
            host_release(peer, s_tok[i].key);
        }
    for (i = 0; i < 8; i++) if (s_replies[i].used && s_replies[i].peer == peer) s_replies[i].used = 0;
    if (peer < 4) host_fes_leave(peer);   /* the lobby no longer waits for it (nor its contest) */
    host_chain_release(peer, "its owner left");   /* its town event is anyone's now */
    s_busyMask &= (uint8_t)~(1u << peer);
    if (peer < 4) s_busySince[peer] = 0;
}

void events_reset(void)
{
    int i;
    skip_barrier_restore();
    for (i = 0; i < LV_MAX; i++) {   /* the session (or the world) ends: held leave-scene resets go in now */
        int mine = mp_player_room(mp_player_index());
        if (s_lv[i].used && mine >= 0 && mine != s_lv[i].room) lv_write(&s_lv[i], "the session ended");
    }
    memset(s_lv, 0, sizeof s_lv);
    memset(&s_lvArm, 0, sizeof s_lvArm);
    s_fishVm = NULL;
    s_storyBusy = 0; s_storyRefusedAt = 0;
    memset(s_held, 0, sizeof s_held);
    memset(s_run, 0, sizeof s_run);
    memset(&s_req, 0, sizeof s_req);
    memset(&s_park, 0, sizeof s_park);
    memset(s_def, 0, sizeof s_def);
    memset(s_one, 0, sizeof s_one);
    memset(&s_chain, 0, sizeof s_chain);
    memset(&s_chainView, 0, sizeof s_chainView);
    memset(&s_morning, 0, sizeof s_morning);
    memset(&s_started, 0, sizeof s_started);
    s_deferredBossRestart = 0;
    memset(&s_every, 0, sizeof s_every);
    memset(&s_pay, 0, sizeof s_pay);
    memset(s_paid, 0, sizeof s_paid);
    memset(&s_skip, 0, sizeof s_skip);
    memset(&s_bhold, 0, sizeof s_bhold);
    memset(&s_bossRun, 0, sizeof s_bossRun);   /* its vm may not outlive the world: tick_skip would write into it */
    memset(s_tok, 0, sizeof s_tok);
    memset(s_replies, 0, sizeof s_replies);
    memset(&s_selfReply, 0, sizeof s_selfReply);
    memset(s_scanCache, 0, sizeof s_scanCache);   /* banks may have been hot-reloaded */
    memset(&s_fes, 0, sizeof s_fes);   /* a scene still held at op 559 starts its contest at its next step */
    memset(&s_lob, 0, sizeof s_lob);
    memset(&s_gm, 0, sizeof s_gm);     /* the next world (or the next sync after a host change) resets the own festival bits */
    s_busyMask = 0;
    if (s_testArmed == 1) s_testArmed = 0;   /* re-arm the pretend holder for the next world */
}

/* chat.c (uimove): this PC's player is held at op 559 in the festival lobby; chat stays open there */
int events_lobby_waiting(void) { return s_fes.state == FS_WAIT; }
int events_busy_mask(void) { return s_busyMask; }

/* Host: the save menu waits while a guest is in an event (story, town event, map scene). Such a scene writes
 * its flags one statement at a time: saved halfway, its trigger is spent while its reward, next chapter or
 * barrier reset never ran, and a reload cannot start it again. Not for ever: a guest frozen in a broken scene
 * would stop every save, so an event older than SAVE_WAIT_MAX no longer counts, and opening the save again
 * within SAVE_FORCE_WINDOW of a refusal saves anyway. A guest that leaves clears its bit (events_player_left). */
#define SAVE_WAIT_MAX      (5 * 60 * 60)   /* frames */
#define SAVE_FORCE_WINDOW  (10 * 60)
static uint32_t s_saveRefusedAt;
static void tick_busy_since(void)
{
    int p;
    for (p = 1; p < 4; p++) {
        if (!(s_busyMask & (1u << p))) s_busySince[p] = 0;
        else if (!s_busySince[p]) s_busySince[p] = now() | 1;
    }
}
int events_save_allowed(void)
{
    int p, who = -1;
    char t[112];
    if (!mp_is_host() || !others()) return 1;
    for (p = 1; p < 4 && who < 0; p++)
        if ((s_busyMask & (1u << p)) && s_busySince[p] && !elapsed(s_busySince[p], SAVE_WAIT_MAX)) who = p;
    /* the busy bit is announced NOTE_AFTER frames after the grant; the token table has the event at once */
    for (p = 0; p < MAX_TOK && who < 0; p++)
        if (s_tok[p].used && s_tok[p].owner >= 1 && s_tok[p].owner < 4 && !elapsed(s_tok[p].since, SAVE_WAIT_MAX)) who = s_tok[p].owner;
    if (who < 0) return 1;
    if (s_saveRefusedAt && !elapsed(s_saveRefusedAt, SAVE_FORCE_WINDOW)) {
        s_saveRefusedAt = 0;
        mp_log("events: saving while player %d is in an event (asked twice)", who + 1);
        snprintf(t, sizeof t, "Saving anyway: Player %d's event may be only half in this save", who + 1);
        toast(t);
        return 1;
    }
    s_saveRefusedAt = now() | 1;
    mp_log("events: save refused: player %d is in an event", who + 1);
    snprintf(t, sizeof t, "Player %d is in a cutscene: save once it ends (open the save again within 10 s to save anyway)", who + 1);
    toast(t);
    return 0;
}

int events_busy_text(char *buf, int n)
{
    int p;
    if (n > 0) buf[0] = 0;
    if (s_fes.state == FS_WAIT) {
        if (n > 0) snprintf(buf, n, "Waiting for players to join the festival contest (%d/%d)", bitcount(s_fes.joined), bitcount(s_fes.need));
        return 1;
    }
    if (s_park.on && s_park.holdSince) {
        if (n > 0) snprintf(buf, n, "Your event waits for Player %d's to finish (your item is kept)", s_park.holder + 1);
        return 1;
    }
    for (p = 0; p < 4; p++) if (s_busyMask & (1u << p)) {
        if (n > 0) snprintf(buf, n, "Player %d is in an event", p + 1);
        return 1;
    }
    return 0;
}

int events_chain_line(char *buf, int n)
{
    int me = mp_player_index();
    if (n > 0) buf[0] = 0;
    if (!others() || !s_chainView.bank || s_chainView.owner < 0 || s_chainView.owner > 3) return 0;
    if (s_chainView.owner == me) {
        if (n > 0) snprintf(buf, n, "Your town event is running: only you can play its steps.");
        return 2;
    }
    if (n > 0) snprintf(buf, n, "Player %d's town event is running: its steps are theirs.", s_chainView.owner + 1);
    return 1;
}

void events_chain_release(void)
{
    if (!s_installed || !s_chainView.bank || s_chainView.owner != mp_player_index()) return;
    mp_log("events: this player gives its town event (bank %d) up", s_chainView.bank);
    if (mp_is_host()) host_chain_release(0, "its owner gave it up");
    else {
        MsgEvent m;
        m.type = M_EVENT; m.seq = 0; m.op = EV_CHAIN_RELEASE; m.key = EVK_SUBEV(s_chainView.bank); m.id = 0;
        mp_lock_send(0, &m, sizeof m);
    }
}

int events_bed_scene(const void *vm)
{
    const uint8_t *sl = s_started.slot;
    if (!s_installed || !vm || vm != s_started.vm || !sl || !sl[SLOT_LOADED]) return 0;
    if (s_started.kind != 0 && s_started.kind != 2) return 0;   /* global bank (1120) or a map bank (the inn, 152) */
    if (*(const int32_t *)(sl + SLOT_KIND) != s_started.kind || *(const int32_t *)(sl + SLOT_INDEX) != s_started.bank) return 0;
    return bank_has(sl, 2, (uint32_t)s_started.pc, NULL);   /* type 2 ActorInteractScene: the bed itself */
}

/* barrierkeep (monsters.c's pause hold): the running scene's reachable code spawns event actors (SC_SPAWN) */
int events_scene_spawns(void)
{
    const uint8_t *vm = *(uint8_t *const *)(ctx_block() + CTX_VM), *sl = s_started.slot;
    uint32_t st;
    if (!s_installed || !vm || vm != s_started.vm || !sl || !sl[SLOT_LOADED]) return 0;
    st = vm_state(vm);
    if (st < 2 || st > 4) return 0;
    if (*(const int32_t *)(sl + SLOT_KIND) != s_started.kind || *(const int32_t *)(sl + SLOT_INDEX) != s_started.bank) return 0;
    return (scene_flags(sl, EV_SCENE_ID(s_started.kind, s_started.bank, s_started.pc), (uint32_t)s_started.pc) & SC_SPAWN) != 0;
}

/* ------------------------------------------------------------------ install */

static void read_test_knobs(void)
{
    const char *e = getenv("RF4MP_EVENTTEST"), *t = getenv("RF4MP_EVENTTOAST"), *p, *sk = getenv("RF4MP_TEST_INTRO_SKIP");
    const char *audit = getenv("RF4MP_SCRIPT_AUDIT");
    if (t) s_toastOn = atoi(t) != 0;
    if (audit) s_scriptAudit = atoi(audit) != 0;
    if (s_scriptAudit) mp_log("script audit: enabled; first-time scene records are written to the multiplayer log");
    if (sk && atoi(sk)) { s_skipTest = 1; mp_log("events test: boss-room entry scenes run without their intro (RF4MP_TEST_INTRO_SKIP)"); }
    if (!e) return;
    if ((p = strstr(e, "busy="))) {
        const char *v = p + 5;
        if (v[0] == '0' && (v[1] == 'x' || v[1] == 'X')) s_testKey = (uint32_t)strtoul(v, NULL, 16);
        else {
            if (strstr(v, "story")) s_testBusy |= TB_STORY;
            if (strstr(v, "subev")) s_testBusy |= TB_SUBEV;
            if (strstr(v, "scene")) s_testBusy |= TB_SCENE;
            if (strstr(v, "festlobby")) s_testBusy |= TB_FESTA;
            if (strstr(v, "all"))   s_testBusy |= TB_STORY | TB_SUBEV | TB_SCENE;
        }
    }
    if ((p = strstr(e, "frames="))) s_testFrames = (uint32_t)strtoul(p + 7, NULL, 0);
    if ((p = strstr(e, "delay=")))  s_testDelay = (uint32_t)strtoul(p + 6, NULL, 0);
    if ((p = strstr(e, "trace=")))  s_trace = atoi(p + 6) != 0;
    mp_log("events test knobs: busy %X key %08X frames %u delay %u trace %d",
           s_testBusy, s_testKey, s_testFrames, s_testDelay, s_trace);
}

void events_install(void)
{
    int i, ok;
    if (s_installed) return;
    read_test_knobs();
    events_reset();
    s_origStep  = (StepFn)RF4(RVA_NpcAi_StepScriptActionSM);
    s_origStart = (StartFn)RF4(RVA_NpcAi_StartEventScriptAtPc);
    for (i = 0, ok = 0; i < N_KICK; i++) ok += hook_call(k_kickSites[i], RVA_NpcAi_StepScriptActionSM, (void *)kick_hook);
    if (ok != N_KICK) mp_log("events: scene kick-off hooks %d/%d", ok, N_KICK);
    for (ok = 0, i = 0; i < N_START; i++) ok += hook_call(k_startSites[i], RVA_NpcAi_StartEventScriptAtPc, (void *)start_hook);
    if (ok != N_START) mp_log("events: scene start hooks %d/%d", ok, N_START);
    skip_install();
    fes_install();
    for (ok = 0, i = 0; i < (int)(sizeof k_storySites / sizeof k_storySites[0]); i++)
        ok += hook_call(k_storySites[i], RVA_NpcAi_CheckSpecialEventCondition, (void *)story_check_hook);
    if (ok != (int)(sizeof k_storySites / sizeof k_storySites[0])) mp_log("events: story check hooks %d/%d", ok, (int)(sizeof k_storySites / sizeof k_storySites[0]));
    for (s_oneSlots = 0, i = 0; i < N_ONEK; i++) {   /* one-shot game events 18 / 26 / 27 / 28: one_hook keeps a lost one */
        uint64_t expect = (uint64_t)(uintptr_t)RF4(k_oneKinds[i].rva), with = (uint64_t)(uintptr_t)k_oneW[i];
        char what[48];
        s_oneOrig[i] = (KindFn)RF4(k_oneKinds[i].rva);
        snprintf(what, sizeof what, "game event %d handler", k_oneKinds[i].kind);
        s_oneSlots += patch_bytes(RVA_EventKindTable + 8u * (uint32_t)k_oneKinds[i].kind, (const uint8_t *)&expect,
                                  (const uint8_t *)&with, 8, what);
    }
    if (s_oneSlots != N_ONEK) mp_log("events: one-shot game event slots %d/%d; a lost one of the others is not retried", s_oneSlots, N_ONEK);
    for (ok = 0, i = 0; i < 2; i++) {   /* ops 640 / 642 in every-PC scenes: paid once */
        uint64_t expect = (uint64_t)(uintptr_t)RF4(k_payOps[i].rva), with = (uint64_t)(uintptr_t)(i ? pay_w1 : pay_w0);
        char what[48];
        s_payOrig[i] = (OpFn)RF4(k_payOps[i].rva);
        snprintf(what, sizeof what, "script op %u (pay once)", k_payOps[i].op);
        ok += patch_bytes(RVA_SceneActionTable + 8u * k_payOps[i].op, (const uint8_t *)&expect, (const uint8_t *)&with, 8, what);
    }
    if (ok != 2) mp_log("events: pay-once ops %d/2; an every-PC scene's prince points may be added per player", ok);
    s_installed = 1;
    mp_log("events installed (toast %s)", s_toastOn ? "on" : "off");
}
