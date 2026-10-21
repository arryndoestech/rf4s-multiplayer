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

/* monsters.c (v4): is another player's boss fight running on this PC's place? (1 / 2 yes, 3 the authority here already won it and stayed, 0 no, -1 unknown yet) */
int monsters_boss_fight_state(void);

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
#define DEFER_GIVEUP     (60 * 60)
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
    int      kind, bank, pc;
    const char *why;
} EvClass;

/* ------------------------------------------------------------------ state */

static int      s_installed, s_toastOn = 1, s_trace;
static uint32_t s_lastToast;
static StepFn     s_origStep;
static StartFn    s_origStart;

/* this PC */
static struct { uint32_t key; uint32_t relAt; int used; } s_held[MAX_HELD];
static struct { uint8_t *vm; uint32_t key; int used; } s_run[MAX_RUN];
static struct { int state; uint8_t seq; uint32_t key, id; uint8_t granted, holder; uint32_t t; } s_req;
static struct { int on; uint8_t *vm; uint8_t *slot; uint32_t pc; EvClass c; uint32_t t; } s_park;
static struct { int on; EvClass c; int room; uint32_t t, next, grantAt; int granted; } s_def;
static uint8_t  s_busyMask;      /* players noted busy (from notes / the host's table) */
/* boss rooms (v4): a late joiner's intro scene runs without its cutscene part */
static struct { int on; uint8_t *vm; uint32_t id; uint32_t pc, pcAt, kicks; } s_skip;
static struct { int on; uint8_t *vm; EvClass c; } s_bossRun;   /* a boss intro running in full here */
static void story_note(int busy);
static struct { int on; uint8_t *vm; uint8_t *slot; uint32_t pc; EvClass c; uint32_t t; } s_bhold;
static int      s_skipTest;      /* RF4MP_TEST_INTRO_SKIP=1: every map-entry scene that spawns event actors runs skipped */
#define BHOLD_MAX 120            /* frames a boss-room intro waits for monsters.c to know whether a fight runs */

/* host only */
static struct { uint32_t key, id; int owner; uint32_t since; int noted; int relBy; uint32_t relAt; int used; } s_tok[MAX_TOK];
static struct { int peer; MsgEventReply r; uint32_t at; int used; } s_replies[8];

/* test knobs (RF4MP_EVENTTEST="busy=story|subev|scene|all|0xKEY,frames=900,delay=20,trace=1") */
#define TB_STORY 1
#define TB_SUBEV 2
#define TB_SCENE 4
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
#define SC_DONE     0x80
#define SCAN_MAX_STMTS 4096
#define SCAN_STACK     96
#define SCAN_CACHE     512

static uint8_t s_seen[0x10000 / 8];
static struct { uint32_t id; uint8_t flags; } s_scanCache[SCAN_CACHE];

static int scan_scene(const uint8_t *buf, uint32_t size, uint32_t entry)
{
    uint16_t stack[SCAN_STACK];
    int sp = 0, n = 0, flags = 0;
    memset(s_seen, 0, sizeof s_seen);
    stack[sp++] = (uint16_t)entry;
    while (sp > 0 && n < SCAN_MAX_STMTS) {
        uint32_t pc = stack[--sp];
        for (;;) {
            uint32_t op, k, cnt;
            if (pc + 2 > size || (s_seen[pc >> 3] & (1u << (pc & 7)))) break;
            s_seen[pc >> 3] |= (uint8_t)(1u << (pc & 7));
            if (++n >= SCAN_MAX_STMTS) break;
            op = rd16(buf + pc);
#define PUSH(t) do { if (sp < SCAN_STACK) stack[sp++] = (uint16_t)(t); } while (0)
            if (op < 0xFFF0) {                                   /* action: op, argc, argc x u16 */
                if (pc + 4 > size) break;
                if (op == 536 || op == 549) flags |= SC_SUBEV;
                else if (op == 559) flags |= SC_FESTIVAL;
                else if (op == 423 || op == 424 || op == 457 || op == 459 || op == 460 || op == 462 || op == 675)
                    flags |= SC_REWARD;
                else if (op >= 153 && op <= 155) flags |= SC_SPAWN;
                pc += 2 * (rd16(buf + pc + 2) + 2);
                continue;
            }
            if (pc + 4 > size && op != 0xFFFF) break;
            switch (op) {
            case 0xFFFF: goto next;                              /* RET */
            case 0xFFF1: case 0xFFFD: case 0xFFFB: pc += 4; continue;   /* FRAME, RET_NZ, EVAL */
            case 0xFFFC: pc += 6; continue;                      /* DIALOG */
            case 0xFFFE: PUSH(rd16(buf + pc + 2)); pc += 4; continue;   /* CALL: target, then back here */
            case 0xFFFA: pc = rd16(buf + pc + 2); continue;      /* JMP */
            case 0xFFF8: case 0xFFF9:                            /* BR_Z / BR_NZ: expr@+2 target@+4 */
                if (pc + 6 > size) goto next;
                PUSH(rd16(buf + pc + 4)); pc += 6; continue;
            case 0xFFF6: case 0xFFF7:                            /* SWITCH(_CLAMP): expr, n, n targets */
                if (pc + 6 > size) goto next;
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
            default: goto next;                                  /* 0xFFF0: not an instruction */
            }
#undef PUSH
        }
    next:;
    }
    return flags;
}

static int scene_flags(const uint8_t *slot, uint32_t id, uint32_t pc)
{
    uint32_t h = (id * 2654435761u) >> 23;   /* 9 bits */
    int f;
    if (s_scanCache[h].id == id && (s_scanCache[h].flags & SC_DONE)) return s_scanCache[h].flags & ~SC_DONE;
    f = scan_scene(*(uint8_t *const *)(slot + SLOT_BUF), *(const uint32_t *)(slot + SLOT_SIZE), pc);
    s_scanCache[h].id = id;
    s_scanCache[h].flags = (uint8_t)(f | SC_DONE);
    return f;
}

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
            if (bank_has(slot, 62, (uint32_t)c->pc, NULL)) { c->hostOnly = 1; c->why = "town-event morning scene"; }
        } else if (bank_has(slot, 50, (uint32_t)c->pc, NULL)) {   /* NPC bank: special thrown item (ring) */
            c->key = EVK_STORY; c->policy = POL_REFUSE; c->why = "special-item reaction";
        }
    } else if (c->kind == 2) {                          /* map bank */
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
            return 0;
        }
    }
    if (c->policy == POL_NONE && (c->kind == 1 || c->kind == 2)) {
        /* an NPC / map scene the bank rule lets through: look at what it does */
        int f = scene_flags(slot, c->id, (uint32_t)c->pc);
        if (f & SC_FESTIVAL) { c->key = EVK_FESTIVAL; c->policy = POL_REFUSE; c->why = "festival contest start"; }
        else if (f & SC_SUBEV) {
            int b = read_flag(GF_REG_SUBEV_NOW, 9);
            if (!b) b = read_flag(GF_REG_SUBEV_RSV, 9);
            c->key = b ? EVK_SUBEV(b) : c->id; c->policy = POL_REFUSE; c->why = "town-event start/finish";
        } else if (f & SC_REWARD) { c->key = c->id; c->policy = POL_REFUSE; c->why = "gives items"; }
    }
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

/* Returns 1 = granted (owner = player), 0 = refused (*holder = owner). *delay: frames to hold the grant. */
static int host_acquire(int player, uint32_t key, uint32_t id, int *holder, uint32_t *delay)
{
    int i;
    *holder = -1; *delay = 0;
    if (test_holds(key)) { *holder = 3; return 0; }
    if ((i = tok_find(key, 1)) < 0) { mp_log("events: token table full; %08X granted untracked", key); return 1; }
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

/* One step of "get token `key`". Called every frame by its waiter until it is not AQ_WAIT. */
static int acquire_step(uint32_t key, uint32_t id, int *holder)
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
            int g = host_acquire(0, key, id, &h, &d);
            if (s_testDelay) {   /* pretend to be a guest: the answer arrives later */
                s_selfReply.used = 1; s_selfReply.seq = s_req.seq; s_selfReply.key = key;
                s_selfReply.granted = (uint8_t)g; s_selfReply.holder = (uint8_t)h; s_selfReply.at = now() + s_testDelay;
            } else on_reply(s_req.seq, key, g, h);
        } else {
            MsgEvent m;
            m.type = M_EVENT; m.seq = s_req.seq; m.op = EV_ACQUIRE; m.key = key; m.id = id;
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
 * choreography ops completing at once: the scene still spawns this PC's own event boss (monsters.c
 * demotes it into the mirror of the authority's boss: HP bar, music, kill list, doors), and every flag
 * and music write still happens. The player stays where it entered. Dialogue lines still show. */
typedef char (__fastcall *OpFn)(void *ctx, uint8_t *vm);
static const struct { uint16_t op; uint32_t rva; uint8_t wait; } k_skipOps[] = {
    {   2, 0x1FAB50, 1 },   /* Wait: still yields one frame (the countdown is cleared) */
    {   4, 0x1FABC0, 1 },   /* WaitPlain */
    { 110, 0x1FCF20, 0 },   /* FaceEventActor */
    { 125, 0x1FBFA0, 0 },   /* MoveActorByOffsetFaceTravel */
    { 129, 0x1FC6D0, 0 },   /* WaitActorMoveDone */
    { 142, 0x204510, 0 },   /* WalkPlayerToAndFace */
    { 145, 0x204A00, 0 },   /* WaitPlayerMoveDone */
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
    { 502, 0x202EE0, 0 },   /* WaitCompanionSettled */
};
#define N_SKIP ((int)(sizeof k_skipOps / sizeof k_skipOps[0]))
static OpFn s_skipOrig[N_SKIP];
static int  s_skipOk;

static char skip_op(int i, void *ctx, uint8_t *vm)
{
    char r;
    if (!s_skip.on || vm != s_skip.vm) return s_skipOrig[i](ctx, vm);
    if (!k_skipOps[i].wait) return 0;                    /* done at once */
    r = s_skipOrig[i](ctx, vm);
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
    int i, ok = 0;
    for (i = 0; i < N_SKIP; i++) {
        uint64_t expect = (uint64_t)(g_base + k_skipOps[i].rva), with = (uint64_t)k_skipW[i];
        char what[48];
        s_skipOrig[i] = (OpFn)(g_base + k_skipOps[i].rva);
        snprintf(what, sizeof what, "script op %u (boss intro skip)", k_skipOps[i].op);
        ok += patch_bytes(RVA_SceneActionTable + 8u * k_skipOps[i].op, (const uint8_t *)&expect, (const uint8_t *)&with, 8, what);
    }
    s_skipOk = ok == N_SKIP;   /* a slot that did not match keeps the game's handler (that op plays normally) */
    if (!s_skipOk) mp_log("events: boss intro skip: %d/%d script op slots patched", ok, N_SKIP);
}

static void skip_begin(uint8_t *vm, const EvClass *c, int state)
{
    char k[64];
    s_skip.on = 1; s_skip.vm = vm; s_skip.id = c->id;
    s_skip.pc = *(uint32_t *)(vm + VM_PC); s_skip.pcAt = now(); s_skip.kicks = 0;
    if (s_def.on && s_def.c.id == c->id) s_def.on = 0;   /* it runs now */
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
    return (c->policy == POL_DEFER || c->box) && slot && (scene_flags(slot, c->id, (uint32_t)c->pc) & SC_SPAWN);
}

/* ------------------------------------------------------------------ the gate */

static void defer_scene(const EvClass *c)
{
    if (c->policy != POL_DEFER) return;
    if (s_def.on && s_def.granted) release_now(s_def.c.key);
    memset(&s_def, 0, sizeof s_def);
    s_def.on = 1; s_def.c = *c; s_def.room = RF4V(uint16_t, RVA_g_currentRoomId);
    s_def.t = now(); s_def.next = now() + DEFER_RETRY;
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
int mp_player_index(void);   /* mp.c */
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
static int story_blocked(void)
{
    if (!others() || is_held(EVK_STORY)) return 0;
    if (s_storyBusy && !elapsed(s_storyBusyAt, STORY_NOTE_MAX)) return 1;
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
        return 0;
    }
    return ((StoryCheckFn)RF4(RVA_NpcAi_CheckSpecialEventCondition))();
}

static void refused(const EvClass *c, int holder)
{
    char k[64];
    mp_log("events: %s (%s) refused: held by player %d", key_name(c->key, k, sizeof k), c->why, holder + 1);
    toast_busy(holder);
    defer_scene(c);
    if (c->key == EVK_STORY) s_storyRefusedAt = now() ? now() : 1;
}

/* A fresh scene on vm (state 4, nothing executed yet). Decides run / park / deny. */
static int gate(uint8_t *vm, int site)
{
    EvClass c;
    int res, holder;
    char k[64];
    if (!s_installed || !vm) return V_RUN;
    {   /* a new scene on a vm that ran a gated one: that one is over */
        int i;
        for (i = 0; i < MAX_RUN; i++) if (s_run[i].used && s_run[i].vm == vm) run_end(i);
    }
    if (s_park.on && s_park.vm == vm) s_park.on = 0;   /* the parked scene was replaced */
    if (s_bhold.on && s_bhold.vm == vm) s_bhold.on = 0;
    if (s_skip.on && s_skip.vm == vm) s_skip.on = 0;   /* the skipped scene is over: a new one starts */
    if (!others() && !s_trace && !s_skipTest) return V_RUN;
    if (!classify(vm, &c)) {
        if (s_trace) mp_log("events: %s scene kind %d bank %d pc 0x%04X: ungated", site ? "start" : "kick", c.kind, c.bank, c.pc);
        return V_RUN;
    }
    if (s_trace) mp_log("events: %s scene %08X -> %s (%s)%s", site ? "start" : "kick", c.id,
                        key_name(c.key, k, sizeof k), c.why, c.hostOnly ? " host-only" : "");
    /* v4: a boss room's entry scene while another player's fight runs here: no token, no intro */
    if (s_skipOk && (others() || s_skipTest) && boss_intro(vm, &c)) {
        int b = s_skipTest ? 1 : monsters_boss_fight_state();
        s_bossRun.vm = vm; s_bossRun.c = c; s_bossRun.on = 1;   /* runs in full now: watched by tick_skip */
        if (b == 3) { boss_room_cleared(&c); return V_DENY; }
        if (b > 0) { skip_begin(vm, &c, b); return V_RUN; }
        if (b < 0) {   /* just arrived: wait (parked) until monsters.c has heard the others' presence */
            s_bhold.on = 1; s_bhold.vm = vm; s_bhold.slot = *(uint8_t **)(vm + VM_BANK);
            s_bhold.pc = *(uint32_t *)(vm + VM_PC); s_bhold.c = c; s_bhold.t = now();
            return V_PARK;
        }
    }
    if (!others()) return V_RUN;
    if (c.hostOnly && !mp_is_host()) {
        mp_log("events: %s is the host's (town-event morning scene); skipped here", key_name(c.id, k, sizeof k));
        return V_DENY;
    }
    if (s_def.on && s_def.c.id == c.id) {   /* the deferred scene itself (or its natural retrigger) */
        s_def.on = 0;
    }
    res = acquire_step(c.key, c.id, &holder);
    if (res == AQ_GRANTED) { run_add(vm, c.key); return V_RUN; }
    if (res == AQ_DENIED) { refused(&c, holder); return V_DENY; }
    s_park.on = 1; s_park.vm = vm; s_park.slot = *(uint8_t **)(vm + VM_BANK);
    s_park.pc = *(uint32_t *)(vm + VM_PC); s_park.c = c; s_park.t = now();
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
    }
    return s_origStep(vm, delta);
}

/* every NpcAi_StartEventScriptAtPc call: gate the step_now = 0 starts (unstepped until the next frame) */
static char __fastcall start_hook(uint8_t *ctx, int slot, unsigned int pc, int stepNow)
{
    char r = s_origStart(ctx, slot, pc, stepNow);
    uint8_t *vm;
    if ((stepNow & 0xFF) || !ctx || !(vm = *(uint8_t **)(ctx + CTX_VM))) return r;
    if (vm_state(vm) == 4 && *(uint32_t *)(vm + VM_PC) == pc && *(uint32_t *)(vm + VM_STACK_TOP) == 0
        && *(uint32_t *)(vm + VM_WAIT) == 0) {
        int v = gate(vm, 1);
        if (v == V_PARK) park(vm);
        else if (v == V_DENY) vm[VM_REPLAY] = 1;   /* the per-frame step runs END first */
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
    res = acquire_step(s_park.c.key, s_park.c.id, &holder);
    if (res == AQ_WAIT) return;
    s_park.on = 0;
    if (res == AQ_GRANTED) run_add(vm, s_park.c.key);
    else { refused(&s_park.c, holder); vm[VM_REPLAY] = 1; }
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
    int res, holder;
    uint8_t *ctx, *scene, *tail;
    if (!s_def.on) return;
    if (RF4V(uint16_t, RVA_g_currentRoomId) != s_def.room || elapsed(s_def.t, DEFER_GIVEUP) || !others()) {
        if (s_def.granted) release_now(s_def.c.key);
        s_def.on = 0;
        return;
    }
    if (!s_def.granted) {
        if (s_park.on || !due(s_def.next)) return;      /* a parked scene owns the request slot */
        res = acquire_step(s_def.c.key, s_def.c.id, &holder);
        if (res == AQ_WAIT) return;
        if (res == AQ_DENIED) { s_def.next = now() + DEFER_RETRY; return; }
        s_def.granted = 1; s_def.grantAt = now();
    }
    if (elapsed(s_def.grantAt, GRANT_UNUSED + DEFER_RETRY)) {   /* could not start it: hand the token back */
        release_now(s_def.c.key);
        s_def.on = 0;
        return;
    }
    if (!scene_idle()) return;
    ctx = ctx_block();
    if (!(scene = *(uint8_t **)(ctx + CTX_SCENE)) || !(tail = *(uint8_t **)(scene + SCENE_TAIL_SLOT))) return;
    if (*(int32_t *)(tail + SLOT_INDEX) != s_def.c.bank || !tail[SLOT_LOADED])
        if (!((LoadBankFn)RF4(RVA_MycfBankSlot_LoadBank))(tail, (unsigned)s_def.c.bank)) { s_def.on = 0; release_now(s_def.c.key); return; }
    *(uint32_t *)(ctx + CTX_PENDING_PC) = (uint32_t)s_def.c.pc;
    *(uint32_t *)(ctx + CTX_AUX) |= 1;
    *(uint64_t *)RF4(RVA_g_gameEventQueue) = GE_RUN_PENDING_PC;
    mp_log("events: deferred scene %08X restarted", s_def.c.id);
    s_def.on = 0;   /* the kick-off at +0x1F512D finds the token held and runs it */
    {               /* handed back unless the scene starts (run_add clears relAt) */
        int h = held_find(s_def.c.key);
        if (h >= 0) s_held[h].relAt = (now() + GRANT_UNUSED) | 1;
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
            else {
                int h; uint32_t d;
                int g = host_acquire(peer, m->key, m->id, &h, &d);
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

void events_tick(void)
{
    if (!s_installed) return;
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
    if (mp_is_host()) tick_host();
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
    s_busyMask &= (uint8_t)~(1u << peer);
}

void events_reset(void)
{
    s_storyBusy = 0; s_storyRefusedAt = 0;
    memset(s_held, 0, sizeof s_held);
    memset(s_run, 0, sizeof s_run);
    memset(&s_req, 0, sizeof s_req);
    memset(&s_park, 0, sizeof s_park);
    memset(&s_def, 0, sizeof s_def);
    memset(&s_skip, 0, sizeof s_skip);
    memset(&s_bhold, 0, sizeof s_bhold);
    memset(s_tok, 0, sizeof s_tok);
    memset(s_replies, 0, sizeof s_replies);
    memset(&s_selfReply, 0, sizeof s_selfReply);
    memset(s_scanCache, 0, sizeof s_scanCache);   /* banks may have been hot-reloaded */
    s_busyMask = 0;
    if (s_testArmed == 1) s_testArmed = 0;   /* re-arm the pretend holder for the next world */
}

int events_busy_text(char *buf, int n)
{
    int p;
    if (n > 0) buf[0] = 0;
    for (p = 0; p < 4; p++) if (s_busyMask & (1u << p)) {
        if (n > 0) snprintf(buf, n, "Player %d is in an event", p + 1);
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ install */

static void read_test_knobs(void)
{
    const char *e = getenv("RF4MP_EVENTTEST"), *t = getenv("RF4MP_EVENTTOAST"), *p, *sk = getenv("RF4MP_TEST_INTRO_SKIP");
    if (t) s_toastOn = atoi(t) != 0;
    if (sk && atoi(sk)) { s_skipTest = 1; mp_log("events test: boss-room entry scenes run without their intro (RF4MP_TEST_INTRO_SKIP)"); }
    if (!e) return;
    if ((p = strstr(e, "busy="))) {
        const char *v = p + 5;
        if (v[0] == '0' && (v[1] == 'x' || v[1] == 'X')) s_testKey = (uint32_t)strtoul(v, NULL, 16);
        else {
            if (strstr(v, "story")) s_testBusy |= TB_STORY;
            if (strstr(v, "subev")) s_testBusy |= TB_SUBEV;
            if (strstr(v, "scene")) s_testBusy |= TB_SCENE;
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
    for (ok = 0, i = 0; i < (int)(sizeof k_storySites / sizeof k_storySites[0]); i++)
        ok += hook_call(k_storySites[i], RVA_NpcAi_CheckSpecialEventCondition, (void *)story_check_hook);
    if (ok != (int)(sizeof k_storySites / sizeof k_storySites[0])) mp_log("events: story check hooks %d/%d", ok, (int)(sizeof k_storySites / sizeof k_storySites[0]));
    s_installed = 1;
    mp_log("events installed (toast %s)", s_toastOn ? "on" : "off");
}
