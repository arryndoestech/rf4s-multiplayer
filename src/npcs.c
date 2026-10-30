/* npcs.c: villagers shared per map. See npcs.h and DESIGN.md ("Villagers").
 *
 * Game structures (RF4S.exe IDB, read-only):
 *   NPC record = *(*(+0xE9C490) + 8 * c), c 1..47 (NpcFriendshipEntry_t, 272 B). It is the WORK
 *   BUFFER of the villager's schedule task (NpcSchedule_TaskCtor +0x22B520 allocates 0x110 B; record
 *   +176 = that task). The task's tick (+0x38) is NpcSchedule_Tick (+0x22BAF0, no actor: steps
 *   record +192/+196 toward the move target, re-plans per time slice) or, once an actor exists,
 *   NpcSchedule_TickActorBehavior (+0x22B580: spawn/place, greetings, chat, daily navigation, and
 *   NpcSchedule_StepTowardMoveTarget +0x22BC10 -> Monster_TryStepWithCollision +0x23A900, which only
 *   writes the actor's velocity +0x70/+0x74). Both start with NpcSchedule_TickActorSpawnAndPlace
 *   (+0x22BDF0): word +20 bit 0x20 = "record room +188 is g_currentRoomId"; no actor and bit 0x20 ->
 *   Actor_SpawnAtPos(g_gameMainTask, c) at record +192/+196 (dword +48 bit 0x20000000 = script
 *   hidden: no spawn unless the pool is paused); word +20 bit 4 set -> g_currentTask->flags |= 0x100
 *   (never call it from outside a task with that bit set).
 *   Record: +20 u16 flags (4 remove, 8 moving, 0x20 on this room), +48 u32 flags (4 recruited,
 *   0x20000000 hidden), +64 Actor_t* on this map (party companions too: actor status 0x200),
 *   +72..+91 the move command (Npc_StartMoveTowards +0x225A90), +176 the schedule task, +188 u16
 *   room, +192/+196 x/y Q12 (record position while no actor), +212 u16 move delay.
 *   Villager actor ("char_npc", Npc_BuildCharNpcActorTask +0x15B340, Actor_AllocTask +0x9EBD0):
 *   task +0x40 = Actor_PostTickEnvironmentalAndStatusDamage (+0xA0530: velocity, push, body and
 *   interaction volumes, node sync), state tick +0x38 = Actor_StateTick_Idle (+0x15FA70, for villagers through a wrapper at +0x15FA50; it turns
 *   velocity into a walk), cb_anim_end = Npc_FinalizeTeleportAndNotify (+0x15EB80: back to the idle
 *   state and clip). +0x1CC action state, +0x1D0 clip (one archive ref: Actor_ClearCurrentAnimAndReset
 *   releases it), +0x9C facing, +0x9E target facing (Npc_SetTargetFacingTowardPlayer writes it),
 *   +0x238 control (0x4 hidden by Script_VMOp_SetNpcVisibility, 0x40000000 not on this room: Actor_RecomputePerFrameVisibilityFlags +0x9FA70).
 *   +0x1E8 u16 outfit variant (Actor_ApplyNpcOutfitVariant +0xA49B0 writes it after attaching the outfit's model).
 *   Scene context +0xE3CB10: +0x08 the scene VM (+0x70 state, 1 idle), +0x20 the actor the player
 *   last interacted with (Npc_OnInteract_QueueEventByStoryGate +0x1F4170 writes it before queueing
 *   game event 4; gifts write it too; cleared only when that actor dies).
 *   Party: g_playerActor[1..2] (+0xE15080 = g_companion1Actor[2]); Companion_SyncToScene(k)
 *   (+0x1EA160, used by Player_SleepInBed and the "leave party" script ops) removes companion k and,
 *   for a villager, runs Companion_DismissNpcAndRestoreSchedule (+0x228540: schedule restored).
 *   Recruiting (Npc_RecruitAsCompanionAndStateClean +0x2282F0) writes no shared "in a party" field:
 *   record +48 bit 4 is per PC (not a synced region), +26 / date bits are synced but not a claim.
 * The villager actor's post-tick and destroy pointers are swapped at runtime, and the schedule task's
 * tick while a remote player talks to the authority's villager. Patched (chat_install, every site
 * byte-checked): the four greeting/chat calls of the schedule AI and the sound/emote calls inside them
 * (E8 call targets), the greeting's gesture call (a mirror's own greeting), six "is X here" and four
 * "where is X" script-op slots of g_sceneActionHandlerTable (226-228, 339; 338 is one of the six). When this PC starts to drive a followed villager, its schedule is
 * re-planned from where it stands (replan: Npc_ApplyScheduleState, the game's own re-plan). */
#include <windows.h>
#include <string.h>
#include <stdlib.h>
#include "rf4s.h"
#include "patch.h"
#include "puppet.h"
#include "hud.h"
#include "charmodel.h"
#include "npcs.h"
#include "relations.h"
#include "adaptdelay.h"
#include "castrules.h"
#include "fault.h"
#include "netguard.h"   /* secgame: item ids, clip times */

/* ---------------------------------------------------------------- RF4S.exe RVAs */
#define NPC_RVA_g_playerActor            0xE15078  /* Actor_t*[3] */
#define NPC_RVA_g_currentMapTask         0xE15188
#define NPC_RVA_g_currentScene           0xE98FA8
#define NPC_RVA_g_globalGameStateFlags   0xE94F6C
#define NPC_RVA_g_currentRoomId          0x9EC578
#define NPC_RVA_g_npcRecordTable         0xE9C490  /* g_gameGlobalsSlotTable.entries[0] -> record*[48] */
#define NPC_RVA_g_currentSceneContext    0xE3CB10  /* +0x08 VM*, +0x20 interaction actor* */

#define NPC_RVA_Actor_PostTickEnvironmental       0xA0530   /* default actor post-tick (expected, chained) */
#define NPC_RVA_Actor_DestroyAndFreeResources     0x9EDC0   /* default actor destroy (fallback) */
#define NPC_RVA_NpcSchedule_Tick                  0x22BAF0  /* schedule task tick, no actor (compared) */
#define NPC_RVA_NpcSchedule_TickActorBehavior     0x22B580  /* schedule task tick, actor present (compared) */
#define NPC_RVA_NpcSchedule_TickActorSpawnAndPlace 0x22BDF0 /* (checked only: its spawn rule is relied on) */
#define NPC_RVA_Npc_FinalizeTeleportAndNotify     0x15EB80  /* (actor): idle state + idle clip */
#define NPC_RVA_Math_Atan2_Q12                    0x1B1900  /* (dx, dy) -> u16 angle (facing convention) */
#define NPC_RVA_nsFileArchive_Load                0x241A50
#define NPC_RVA_nsFileArchive_Release             0x241B80
#define NPC_RVA_Actor_ApplyAnimArchiveToWidget    0x1B6390
#define NPC_RVA_Companion_SyncToScene             0x1EA160  /* (u8 k): companion k leaves the party */
#define NPC_RVA_Item_SpawnVisualTask              0xE9A20   /* (parent task, u16 record[14]) -> item task (+0xB0 the actor) */
#define NPC_RVA_Actor_BeginCarryingHeldEntity     0xEBBC0   /* Actor_BeginCarryingHeldEntityWithCloth(item, carrier) */
#define NPC_RVA_Task_MarkForDestruction           0xA17A0   /* (actor) */
#define NPC_RVA_g_gameMainTask                    0xE12878
#define NPC_RVA_g_mmixRandomState                 0xE980A8
#define NPC_RVA_g_itemDiscoveredBitset            0xE94110  /* 160 B, a synced region: Item_SpawnVisualTask sets bits */
#define NPC_RVA_Actor_ApplyNpcOutfitVariant       0xA49B0   /* (actor, u16 variant) -> 1 applied / 0 refused (charmodel.c may detour its entry) */
/* greetings and chats of the schedule AI (chat_install) */
#define NPC_RVA_NpcAi_TickProximityGreeting       0x22C7E0  /* (record): greet the player walking up (voice, gesture, emote) */
#define NPC_RVA_Npc_TickSocialChatWithNearbyNpc   0x22F030  /* (record) -> 1 chatting: turn to a villager nearby, gesture, emote, voice */
#define NPC_RVA_NpcAi_TickNpcToNpcGreeting        0x22CA60  /* NpcAi_TickNpcToNpcGreetingAndTimeVoice (record): two villagers meet, time-of-day voice */
#define NPC_RVA_NpcAi_ScanForNearbyVillager       0x22EE40  /* NpcAi_ScanForNearbyVillagerAndReact (record) -> 1: the same chat at a schedule spot */
#define NPC_RVA_Sfx_PlayAtWorldPos                0xA4770   /* (id, x, y, volume) */
#define NPC_RVA_Actor_ShowEmote                   0xA52E0   /* (actor, icon): emote balloon (IDB: Npc_StopAnimAndClearOutfitOverride) */
#define NPC_RVA_Npc_PlayActionId                  0x226140  /* (u16 c, action, flag): a villager action (the greeting gesture) */
#define NPC_SITE_GreetAct    0x22C9D3   /* NpcAi_TickProximityGreeting: call Npc_PlayActionId(c, g_npcGreetingActionIdByNpcId[c-1], 0); result unused */
/* take-over: the game's own re-plan (replan) */
#define NPC_RVA_Npc_ApplyScheduleState            0x226960  /* (u16 c, u8 state): re-plan the villager from where it stands (script op ApplyNpcScheduleState) */
#define NPC_RVA_g_gameFlagsBuffer                 0xE9E4B0  /* -> {u32 zone2_base, u32, u32 *bits} */
#define NPC_RVA_GameFlags_ReadField               0x1D74B0  /* (int *out, char buf, int bit, int width) -> ok */
#define NPC_GF_REG_WIFE_ID                        0xC6      /* 5 bits: the spouse's char id (id 0 in the "is X here" ops) */
#define NPC_SITE_Greet       0x22B7EA   /* NpcSchedule_TickActorBehavior: call NpcAi_TickProximityGreeting (char <= 25) */
#define NPC_SITE_Chat        0x22B811   /* ... call Npc_TickSocialChatWithNearbyNpc (char < 24, record +228 bit 0 clear; result unused) */
#define NPC_SITE_NpcGreet    0x22B819   /* ... call NpcAi_TickNpcToNpcGreetingAndTimeVoice */
#define NPC_SITE_Scan        0x22D9EA   /* NpcSchedule_TickActiveBehavior (record +240, run from NpcSchedule_FinalizeDailyResetAndDispatchNavigation): call NpcAi_ScanForNearbyVillagerAndReact */
/* inside those four: what the mirrors are sent (cap_*) */
static const uint32_t k_sfxSites[] = {
    0x22C8C2, 0x22C98A,   /* NpcAi_TickProximityGreeting: the greeting voice (Npc_PickGreetingVoiceSfx) */
    0x22CC44,             /* NpcAi_TickNpcToNpcGreetingAndTimeVoice: the time-of-day voice */
    0x22AC28,             /* Npc_SetActionTimer's tail jump (E9): the chat voice (Actor_GetSfxIdForChar); called by the
                             chat (+0x22F290) and the scan (+0x22EFEA), and by others outside a capture (passed through) */
};
static const uint32_t k_emoteSites[] = {
    0x22CA4A,             /* NpcAi_TickProximityGreeting: the daily emote by friendship (heart / note / !) */
    0x22F29C,             /* Npc_TickSocialChatWithNearbyNpc: the chat emote (icon 1..13) */
    0x22EFF6,             /* NpcAi_ScanForNearbyVillagerAndReact: the same */
};
/* script ops that ask "is X here" (g_sceneActionHandlerTable +0x4DB790, 8 B per op; handler (ctx, vm), result vm +64) */
#define NPC_RVA_SceneActionTable                  0x4DB790
static const struct { uint16_t op; uint32_t rva; } k_hereOps[] = {
    { 240, 0x1FE4F0 }, { 241, 0x1FE4F0 },   /* IsNpcGroupPresentNearby (Script_QueryNpcGroupPresentNearby): args 1.. are villagers */
    { 257, 0x2007E0 }, { 258, 0x2007E0 },   /* IsNpcGroupFreeToComment (NpcAi_AllNpcsEligibleForFlavorComment): args 0.. */
    { 282, 0x205940 },                      /* IsNpcActorPresent (ScriptVMOp282_QueryNpcActorPresent): arg 0 */
    { 338, 0x203B50 },                      /* IsNpcOnPlayerMap (Script_VMOp_GetNpcScheduleMatchAndId): arg 0; vm +68 (its map) kept */
};

static const struct { uint32_t rva; uint8_t n; uint8_t b[16]; const char *name; } s_sig[] = {
    { NPC_RVA_Actor_PostTickEnvironmental,   16, {0x40,0x57,0x48,0x83,0xEC,0x40,0xF6,0x81,0x3C,0x02,0x00,0x00,0x04,0x48,0x8B,0xF9}, "Actor_PostTickEnvironmentalAndStatusDamage" },
    { NPC_RVA_Actor_DestroyAndFreeResources, 16, {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x6C,0x24,0x10,0x48,0x89,0x74,0x24,0x18,0x57}, "Actor_DestroyAndFreeResources" },
    { NPC_RVA_NpcSchedule_Tick,              15, {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x74,0x24,0x10,0x57,0x48,0x83,0xEC,0x20}, "NpcSchedule_Tick" },
    { NPC_RVA_NpcSchedule_TickActorBehavior, 10, {0x40,0x53,0x55,0x56,0x48,0x83,0xEC,0x50,0x48,0x8B}, "NpcSchedule_TickActorBehavior" },
    { NPC_RVA_NpcSchedule_TickActorSpawnAndPlace, 16, {0x40,0x55,0x53,0x57,0x48,0x8D,0x6C,0x24,0xB9,0x48,0x81,0xEC,0xE0,0x00,0x00,0x00}, "NpcSchedule_TickActorSpawnAndPlace" },
    { NPC_RVA_Npc_FinalizeTeleportAndNotify, 9,  {0x48,0x85,0xC9,0x0F,0x84,0xC8,0x0A,0x00,0x00}, "Npc_FinalizeTeleportAndNotify" },
    { NPC_RVA_Math_Atan2_Q12,                10, {0x45,0x33,0xD2,0x85,0xC9,0x7E,0x5E,0x85,0xD2,0x7E}, "Math_Atan2_Q12" },
    { NPC_RVA_nsFileArchive_Load,            10, {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x6C,0x24,0x10}, "nsFileArchive_Load" },
    { NPC_RVA_nsFileArchive_Release,         10, {0x40,0x53,0x57,0x41,0x56,0x48,0x83,0xEC,0x40,0x48}, "nsFileArchive_Release" },
    { NPC_RVA_Actor_ApplyAnimArchiveToWidget,10, {0x48,0x85,0xC9,0x0F,0x84,0x6B,0x03,0x00,0x00,0x55}, "Actor_ApplyAnimArchiveToWidget" },
};
static const struct { uint32_t rva; uint8_t n; uint8_t b[16]; const char *name; } s_sigDismiss =
    { NPC_RVA_Companion_SyncToScene,         9,  {0x40,0x53,0x48,0x83,0xEC,0x20,0x0F,0xB6,0xC1}, "Companion_SyncToScene" };
/* Actor_ApplyNpcOutfitVariant: bytes 5..15 of its prologue (charmodel.c's entry detour replaces the first
 * five with E9 rel32 and runs them from its trampoline; it passes every actor but the costumed player through) */
static const uint8_t s_sigOutfitTail[11] = { 0x48,0x89,0x6C,0x24,0x18,0x48,0x89,0x74,0x24,0x20,0x57 };
/* the take-over re-plan and the spouse lookup (each turns only its own feature off) */
static const uint8_t s_sigApplyState[16] = { 0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x74,0x24,0x10,0x57,0x48,0x83,0xEC,0x20,0x48 };
static const uint8_t s_sigReadField[16]  = { 0x40,0x53,0x48,0x83,0xEC,0x20,0x45,0x8B,0xD1,0x45,0x8B,0xC8,0x48,0x8B,0xD9,0x84 };
/* scene cast (cast_*): the scene host's action dispatcher, the talk start, the villager unlock gates */
#define NPC_RVA_SceneAction_Dispatch              0x1F4AC0  /* SceneAction_DispatchTableWithCleanup (int op, ScriptVMContext *vm, void *host+0x68) */
#define NPC_RVA_Npc_OnInteract_QueueEvent         0x1F4170  /* Npc_OnInteract_QueueEventByStoryGate (actor): ctx +0x20 = actor, game event 4 queued */
static const uint32_t k_talkSites[] = { 0x166CEA, 0x166F60, 0x167022 };   /* Player_TickFieldInteraction: its three calls (result unused;
                                                                            each then sets the player's interaction cooldown +0x743 = 8) */
#define NPC_RVA_Schedule_ApplyStoryGates          0x231A50  /* Schedule_ApplyStoryGatesAndFestivalNpcSubstitution (u16 *id, u8 *state) -> 1 hidden by a gate */
#define NPC_RVA_NpcSchedule_ResetParsePlan        0x2262C0  /* NpcSchedule_ResetParsePlanAndApplyCalendar (u16 c, u8 state) */
#define NPC_RVA_g_storyProgressFlag9bit           0xE94F70  /* u32 cache of REG_MAIN_SCENARIO (game flag bit 0, 9 bits) */
static const uint8_t s_sigDispatch[12]  = { 0x41,0x54,0x41,0x55,0x41,0x56,0x41,0x57,0x48,0x83,0xEC,0x28 };
static const uint8_t s_sigGates[12]     = { 0x40,0x53,0x55,0x57,0x41,0x54,0x41,0x55,0x48,0x83,0xEC,0x30 };
static const uint8_t s_sigResetPlan[6]  = { 0x40,0x53,0x48,0x83,0xEC,0x40 };

/* ---------------------------------------------------------------- struct offsets */
#define T_FLAGS        0x20       /* Task_t: 0x100 kill */
#define T_POOL         0x18       /* -> pool: +112 / +116 paused */
#define T_TICK         0x38
#define T_POST_TICK    0x40
#define T_DESTROY      0x50
#define T_WORK         0xB0
#define TF_KILL        0x100u

#define A_TASK         0x000
#define A_CHAR         0x008
#define A_STATUS       0x010      /* 0x200 party (companion) */
#define A_NODE         0x018      /* scene node: +8 bit 0 hidden, bit 2 loop (Npc_FinalizeTeleportAndNotify) */
#define A_MODEL        0x020      /* +384 rate, +392 time */
#define A_Z            0x050
#define A_X            0x058
#define A_Y            0x05C
#define A_DEPTH        0x060
#define A_PREV         0x064
#define A_VEL          0x070      /* x, y, z velocity (Monster_TryStepWithCollision writes x/y) */
#define A_DRIFT        0x07C      /* push accumulators */
#define A_SCALE        0x088
#define A_FACING       0x09C
#define A_FACING_TGT   0x09E      /* target facing (Npc_SetTargetFacingTowardPlayer) */
#define A_MODEL_YAW    0x0A2
#define A_ACTION_STATE 0x1CC
#define A_ANIM_ID      0x1D0
#define A_MODEL_RES    0x1D8
#define A_OUTFIT       0x1E8      /* u16 outfit variant (Actor_ApplyNpcOutfitVariant) */
#define A_CONTROL      0x238      /* 0x4 hidden (script), 0x40 range-cull exempt, 0x40000000 not on this room */
#define A_EMOTE        0x140      /* u32 the emote balloon shown (Actor_ShowEmote +0xA52E0 writes it) */
#define A_CONTROL2     0x23C      /* bit 0x20: the emote was taken down (Actor_ShowEmote(actor, 0)) */
#define SF_PARTY       0x200u
#define N_FLAGS        0x008
#define M_RATE         384
#define M_TIME         392
#define N_LOOP         0x4u

#define R_FLAGS20      20         /* u16: 4 remove (spawn-and-place kills g_currentTask), 8 moving, 0x20 on this room */
#define R_FLAGS48      48         /* u32: 4 recruited, 0x20000000 hidden, 0x10000000 no minimap icon (below); runtime, not saved or synced */
#define R_MM_NOICON    0x10000000u
#define R_ACTOR        64
#define R_TASK         176
#define R_ROOM         188
#define R_X            192
#define R_Y            196
#define R_ROOM_AWAY    871        /* the schedule's "not on any map" room (NpcSchedule_Tick skips it) */
#define R_STATE        17         /* u8 the schedule state applied today (Npc_ApplyScheduleState writes it; 0..15) */
#define R_FLAGS52      52         /* u32: 0x1000 engaged / conversation state (Npc_ApplyScheduleState's first branch) */
#define R_MOVE_DELAY   212        /* u16 frames before the schedule steps again (the greeting gesture sets 60) */
#define R_REACTION     216        /* u8 2 = turned toward the player after a greeting gesture */
#define R_FLAGS228     228        /* u8: bit 0 (Npc_ApplyScheduleState's second branch, with a walkability test) */
/* record +48 bit 0x80: parked by this PC's story. Script op 222 LockNpcPose (ScriptVMOp_NpcLockFacingAndSetActionFlags
 * +0x1FD6E0, the only writer: |= 0x10080, +170 = the facing) after the scene has placed or walked the villager. At the
 * scene's end NpcAi_ResetNpcSceneStateAfterEvent (+0x2265D0) keeps +48 0x10000 for such a record (no daily navigation:
 * NpcSchedule_TickActorBehavior tests it at +0x22B7EF) and sets 0x2000 with the actor's position as the "locked in
 * place" spot (+172/+174); every other villager's 0x10000 is cleared there. Cleared only by Npc_ApplyScheduleState's
 * third branch (+0x226B27, mask 0xFFFFEF7F: script ops ApplyNpcScheduleState) and Npc_ResetDailyScheduleAndAi
 * (+0x2261D0, mask 0xFFF6DB77: ApplyPendingNpcPlan / NpcSchedule_ResetParsePlanAndApplyCalendar +0x2262C0);
 * Day_RefreshNpcSchedules (+0x226B40, test at +0x226C26) skips such records. Runtime state: neither saved nor synced.
 * The intro parks Volkanon in the player's room this way (bank 211: pc 0x1958 after the warp-arrival scene, 0x1B14,
 * and the StoryMapScenes for map 64 chapters 5/6/8 at 0x1B3E/0x1B56/0x1B6E) and Clorica with the apple pie
 * (0x1EA8, 0x1F96; 0x1B86/0x1B9E), and the story talks wait for them there (StoryChapterTalk, type 72). */
#define R_STORY_LOCK   0x80u

#define CTX_VM         0x08
#define CTX_INTERACT   0x20
#define CTX_STATE      0x74       /* u32 g_currentSceneContext +116: 0x8000 cutscene state entered (warp chains keep it) */
#define CTX_PLACED     0x160      /* u32 +352: villagers placed by TeleportActor / PlaceActorAndFace (not a hold) */
#define VM_STATE       0x70
#define VM_HOST        0x18       /* ScriptVMContext: SceneState_t* host (its +0x58 = the action dispatcher) */
#define HOST_DISPATCH  0x58

#define GSF_FADE_      0x8000000u
#define GSF_ARRIVING_  0x800000u
#define GSF_NOT_GAME   0x401000u
#define GSF_MENU_      0x800u

#define AT(T, p, off) (*(T *)((uint8_t *)(p) + (off)))

typedef void     (__fastcall *ActorFn)(void *actor);
typedef void     (__fastcall *DestroyFn)(void *actor, void *arg);
typedef void     (__fastcall *ApplyAnimFn)(void *model, void *archive);
typedef void    *(__fastcall *LoadFn)(int index, int flags, int64_t a3, int64_t a4);
typedef void     (__fastcall *ReleaseFn)(int index, int a2);
typedef uint16_t (__fastcall *Atan2Fn)(int dx, int dy);
typedef void     (__fastcall *SyncSceneFn)(uint8_t k);
typedef int64_t  (__fastcall *OutfitFn)(void *actor, uint32_t variant);

/* ---------------------------------------------------------------- tuning */
#define NPC_SEND_EVERY  2         /* authority ticks between NK_STATES (30 Hz) */
#define NPC_FULL_EVERY  30        /* every villager re-sent this often */
#define INTERP_DELAY    6         /* start: mirrors play this many authority ticks behind the newest stamp (adaptdelay.h) */
#define DELAY_LO        (NPC_SEND_EVERY + 0.5)
#define DELAY_HI        15.0
#define RING            8
#define STREAM_FRESH    45        /* no NK_STATES for this long: the stream counts as gone */
#define STREAM_SETTLE   30        /* ticks of a stream before absence hides anything */
#define ABSENT_HIDE     90        /* not in the roster this long: hidden here (20 before 2026-10-21: villagers
                                     that dropped out for a moment blinked out and in) */
#define TELEPORT_Q12    (64 << 12)
#define KEEP_CLIPS      6
#define MAX_HOOK        32
#define BUSY_LINGER     30        /* a talk counts this long after it ended (the villager stays turned) */
#define BUSY_RESEND     60
#define HOLD_TIMEOUT    240       /* authority: a hold not refreshed this long ends */
#define SPAWN_GAP       120
#define SPAWN_TRIES     4
#define PARTY_RESEND    300
#define DISMISS_GAP     60
#define TURN_STEP       0x0C00    /* hold: facing turn per tick */
#define OUTFIT_GAP      60        /* mirror: at most one outfit change per villager this often */
#define OUTFIT_SETTLE   10        /* ... and not before it has followed the stream this long (a fresh spawn) */

enum { MODE_PASS = 0, MODE_FOLLOW, MODE_HIDE, MODE_HOLD };

typedef struct {
    uint8_t  *actor, *task;       /* actor NULL = free entry */
    void     *origPost;
    DestroyFn origDestroy;
    int       orphan;             /* world torn down: only the destroy chain is left */
    uint8_t   chr;
    int       mode;
    uint16_t  keep[KEEP_CLIPS];
    int       nkeep;
    uint32_t  appliedStamp;       /* newest stamp whose clip time was written */
    /* hold (authority) */
    uint8_t  *schedTask;
    void     *schedTick;          /* the schedule task's tick while it is parked */
    int32_t   holdX, holdY;
    int       holdFace;           /* player index to face */
    /* authority: exempt from the range freeze while a puppet is near (as monsters.c's trk_near_puppets) */
    uint8_t   forcedNear, hadNear;
    /* mirror: the held item put into its hands for the stream (held_sync) */
    uint8_t  *heldOurs;
    uint32_t  heldAt;
    /* mirror: the authority's outfit (outfit_sync); variants + 1, 0 = none */
    uint32_t  followAt;           /* s_tick it entered FOLLOW */
    int32_t   blendX, blendY;     /* FOLLOW: where it stood minus the stream's spot when it started following */
    uint8_t   blendLeft, blendSet;
    uint32_t  outfitAt;
    uint8_t   outfitReq;          /* the streamed outfit last acted on */
    uint8_t   outfitOurs;         /* what it wore right after our change (a different value = the local game changed it) */
    uint16_t  outfitLocal;        /* the local game's choice, put back when this PC drives it again */
    uint32_t  emoteOffAt;         /* mirror: since when its emote balloon is up here but not on the streamed villager */
} Hook;

typedef struct { uint32_t stamp; uint8_t have; NpcState s; } Ent;

typedef struct {
    Ent      ring[RING];
    uint32_t absentSince;         /* s_tick it left the roster (0 = in it) */
    uint8_t  inRoster;            /* authority: in the last roster sent (diagnostics) */
    uint32_t outLogAt;            /* authority: last "left the roster" log */
    uint32_t spawnAt;
    uint8_t  spawnTries;
    /* try_spawn rewrote this PC's schedule record (room, x/y) to show the authority's villager here:
     * the values it had, put back once this PC would drive the villager itself (see unforce) */
    uint8_t  forced;
    uint16_t origRoom, forcedRoom;
    int32_t  origX, origY;
    /* authority */
    NpcState last;
    uint8_t  lastValid;
    int8_t   heldBy;              /* player whose talk holds it, -1 none */
    uint32_t heldRx;
    /* this PC set record +48 R_MM_NOICON (minimap_tick) */
    uint8_t  mmHidden;
    /* record +48 R_STORY_LOCK seen (modes_tick: logged on change) */
    uint8_t  storyHeld;
    /* this PC set record +48 R_MM_NOICON while the game's own bit was already set (minimap_tick: leave it) */
    uint8_t  mmGame;
    /* scene cast (cast_*): the owner's stream of this villager (NK_STATES cast = 1, from player cringSrc) */
    Ent      cring[RING];
    int8_t   cringSrc;
    uint32_t cAbsentSince;        /* left the owner's cast roster (0 = in it) */
    int8_t   castMode;            /* CAST_* (castrules.h) as modes_tick last decided */
    int8_t   castSrc;             /* FOLLOW reads cring (player index), -1 = the authority's ring */
    uint8_t  touchedSinceForce;   /* a scene of this PC addressed it after try_spawn forced its record */
    uint8_t  claimToast;          /* "in Player N's event" said for this claim */
    NpcState clast;               /* claimant: last state sent in the cast stream */
    uint8_t  clastValid;
} Chr;

static int       s_ok, s_okDismiss, s_okOutfit, s_spawnOn = 1;
static uint8_t   s_msgType;
static uint32_t  s_tick;
static Hook      s_hook[MAX_HOOK];
static Chr       s_chr[NPC_CHARS];
static uint16_t  s_room;
static uint32_t  s_place;
static int       s_role;
/* mirror stream */
static int       s_src = -1;          /* player index whose stream the entries hold */
static uint32_t  s_srcSince;
static uint32_t  s_newest;
static int       s_haveNewest;
static double    s_play;
static int       s_playValid;
static AdaptDelay s_ad;           /* how far behind the authority's newest stamp the mirrors play */
static uint32_t  s_lastRx;
static uint64_t  s_roster;
static int       s_rosterValid;
/* authority */
static uint32_t  s_lastFull;
/* local talk */
static uint8_t   s_busyChar;          /* villager my player talks with now (0 none) */
static uint32_t  s_busyEnd;           /* s_tick the talk ended (linger) */
static uint8_t   s_busySentChar;
static uint32_t  s_busySentAt, s_busySeq;
static int       s_busySentTo = -1;
static int       s_menuFromTalk;
/* parties */
static uint64_t  s_myParty;
static uint16_t  s_partySeq;
static uint16_t  s_claimSeq[NPC_CHARS];
static uint32_t  s_partySentAt;
static uint8_t   s_owner[NPC_CHARS];
static uint16_t  s_ack[4];
static int       s_ownersValid;
static uint32_t  s_dismissAt;
/* host */
static uint64_t  s_pmask[4];
static uint16_t  s_pseq[4];
static int       s_ownersDirty;
static uint32_t  s_ownersSentAt;
/* greetings and chats (chat_install): authority -> mirrors as NK_STATES trailer events */
#define NEV_SENDS       3         /* each event rides in this many NK_STATES in a row */
#define NEV_QUEUE       16
#define NEV_STALE       60        /* ticks: older events are dropped (authority: unsent; mirror: behind the play clock) */
static int       s_okChat, s_okCap, s_okHere, s_okGreetLocal, s_okReplan, s_okSpouse;
static uint8_t  *s_greetLocal;        /* mirror: the record whose greeting runs for this PC's own player (gesture skipped) */
static uint32_t  s_greetLocalN;
static uint8_t  *s_capRec;            /* authority: the record whose greeting/chat runs now (its sounds and emotes are sent) */
static struct { NpcEvent e; uint8_t sends; } s_aev[NEV_QUEUE];
static int       s_naev;
static uint16_t  s_evSeq;
static NpcEvent  s_mev[NEV_QUEUE];    /* mirror: waiting for the play clock */
static int       s_nmev;
static uint16_t  s_evLast;            /* mirror: newest seq taken from this stream */
static int       s_evValid;
static uint32_t  s_evPlayed, s_evSkipped, s_evLogAt, s_chatQuiet;
/* scene cast (cast_*, DESIGN.md section 10b) */
#define CLAIM_RESEND    120       /* NK_CLAIM / NK_CLAIMS re-sent this often */
#define CLAIM_TIMEOUT   600       /* host: a guest's claims not refreshed this long end */
#define CAST_GRACE      120       /* a claim lasts this long after the last scene use or hold */
#define CAST_WEAK_CAP   72000     /* a pin / engaged / delay / cast-hidden hold keeps a claim at most 20 min after the scene */
#define CHAIN_CAP       36000     /* ctx +116 0x8000 counts as a running chain at most 10 min after the VM last ran */
#define EMOTE_STALE     90        /* mirror: a balloon up here but not on the streamed villager this long is taken down */
static int       s_okDispatch, s_okTalkGate, s_okGate, s_okNavGuard;
static uint64_t  s_runTouched;        /* addressed by the running scene (chain) of this PC */
static uint64_t  s_gateTouched;       /* addressed by a scene of this PC since the last unlock-gate look */
static uint64_t  s_myPin, s_myEngage, s_myDelay;   /* holds this PC's own ops wrote (+228 bit 0, +52 0x1000, +212) */
static uint32_t  s_lastVmAt;
static CastLocal s_cl[NPC_CHARS];
static uint64_t  s_claimSent, s_activeSent;
static uint16_t  s_castSeq, s_claimRoomSent[NPC_CHARS], s_claimMyRoomSent;
static uint32_t  s_claimSentAt;
/* the host's table, and every PC's copy of it */
static CastHost  s_ch;
static uint16_t  s_chVroom[4][NPC_CHARS], s_chProom[4];
static uint64_t  s_chActive[4];
static int       s_chDirty;
static uint32_t  s_chSentAt;
static uint8_t   s_cOwner[NPC_CHARS];
static uint64_t  s_cActive;
static uint16_t  s_cVroom[NPC_CHARS], s_cProom[4];
static int       s_cValid;
/* receivers: one clock per claimant's cast stream */
typedef struct { uint32_t newest, lastRx, since; int haveNewest, playValid; double play; AdaptDelay ad; uint64_t roster; int rosterValid; } CastClk;
static CastClk   s_cc[4];
static uint32_t  s_peerBusy[4];       /* ticks PST_BUSY seen in a row (the "in a cutscene" toast once per scene) */
static uint32_t  s_talkToastAt;
/* villager unlocks (gate_tick) */
static uint8_t   s_gateKey[NPC_CHARS];
static int       s_gateValid;

/* ---------------------------------------------------------------- helpers */

static uint8_t **party(void)  { return (uint8_t **)RF4(NPC_RVA_g_playerActor); }
static uint32_t gsf(void)     { return RF4V(uint32_t, NPC_RVA_g_globalGameStateFlags); }
static uint16_t room_id(void) { return RF4V(uint16_t, NPC_RVA_g_currentRoomId); }
static int scene_on(void)     { return RF4V(void *, NPC_RVA_g_currentScene) != NULL; }
/* a script scene runs on this PC's scene VM (g_currentSceneContext +0xE3CB10, +8 -> VM, +0x70 state
 * 2/3/4): story and tutorial scenes, talks. g_currentScene alone misses them. */
static int vm_scene_on(void)
{
    uint8_t *vm = *(uint8_t **)((uint8_t *)RF4(0xE3CB10) + 8);
    uint32_t st;
    if (!vm) return 0;
    st = AT(uint32_t, vm, 0x70);
    return st >= 2 && st <= 4;
}
static int me(void)           { return mp_player_index(); }
static int slot_of_player(int p) { int m = me(); return (p == 0 && m != 0) ? m : p; }

static int field_ok(void)
{
    return mp_world_ready() && party()[0] && RF4V(void *, NPC_RVA_g_currentMapTask)
        && !(gsf() & (GSF_ARRIVING_ | GSF_NOT_GAME | GSF_FADE_));
}

static uint8_t *record(int c)
{
    uint8_t **tbl = RF4V(uint8_t **, NPC_RVA_g_npcRecordTable);
    return (tbl && c > 0 && c < NPC_CHARS) ? tbl[c] : NULL;
}

static int task_killed(const uint8_t *a)
{
    const uint8_t *t = a ? AT(uint8_t *, a, A_TASK) : NULL;
    return !t || (AT(uint32_t, t, T_FLAGS) & TF_KILL);
}

static int pool_paused(const uint8_t *task)
{
    uint8_t *pool = task ? AT(uint8_t *, task, T_POOL) : NULL;
    return !pool || AT(uint32_t, pool, 112) || AT(uint32_t, pool, 116);
}

/* the villager is parked here by this PC's own story (R_STORY_LOCK): this PC's game drives it, whatever the
 * stream says (never followed, never hidden, never re-planned or put back by unforce) */
static int story_held(const uint8_t *r) { return r && (AT(uint32_t, r, R_FLAGS48) & R_STORY_LOCK) != 0; }

static int in_my_party(const uint8_t *a)
{
    uint8_t **pa = party();
    return a && (a == pa[1] || a == pa[2]);
}

/* The villager actor of char c on this map that the sync may drive: record +64, alive, not a party
 * member (a companion is companions.c's), on this room. */
static uint8_t *town_actor(int c)
{
    uint8_t *r = record(c), *a = r ? AT(uint8_t *, r, R_ACTOR) : NULL;
    if (!a || task_killed(a) || in_my_party(a)) return NULL;
    if ((AT(uint32_t, a, A_STATUS) & SF_PARTY) || (AT(uint32_t, a, A_CONTROL) & 0x40000000u)) return NULL;
    if ((uint32_t)AT(uint32_t, a, A_CHAR) != (uint32_t)c) return NULL;
    return a;
}

static int remote_party(int c)
{
    return s_ownersValid && c > 0 && c < NPC_CHARS && s_owner[c] != NPC_NOBODY && s_owner[c] != me();
}

static Hook *hook_of(const void *actor)
{
    int i;
    if (!actor) return NULL;
    for (i = 0; i < MAX_HOOK; i++) if (s_hook[i].actor == actor) return &s_hook[i];
    return NULL;
}

static void keep_clip(Hook *h, uint16_t id)
{
    int i;
    for (i = 0; i < h->nkeep; i++) if (h->keep[i] == id) return;
    if (h->nkeep == KEEP_CLIPS) {
        ((ReleaseFn)RF4(NPC_RVA_nsFileArchive_Release))(h->keep[0], 0);
        memmove(h->keep, h->keep + 1, sizeof h->keep[0] * (KEEP_CLIPS - 1));
        h->nkeep--;
    }
    ((LoadFn)RF4(NPC_RVA_nsFileArchive_Load))(id, 0x40, 0, 0);
    h->keep[h->nkeep++] = id;
}

static void release_clips(Hook *h)
{
    int i;
    for (i = 0; i < h->nkeep; i++) ((ReleaseFn)RF4(NPC_RVA_nsFileArchive_Release))(h->keep[i], 0);
    h->nkeep = 0;
}

static void send_room(int reliable, const void *msg, int len) { mp_monster_send(reliable, msg, len); }

static void fill_hdr(NpcMsgHdr *h, uint8_t kind, int to, uint8_t count)
{
    memset(h, 0, sizeof *h);
    h->type = s_msgType;
    h->kind = kind;
    h->from = (uint8_t)me();
    h->to = (uint8_t)to;
    h->room = room_id();
    h->count = count;
    h->version = NPC_VER;
    h->place = monsters_place_key();
}

/* ---------------------------------------------------------------- hold (authority): park the schedule */

static void hold_end(Hook *h, const char *why)
{
    uint8_t *r = record(h->chr);
    if (h->schedTask && !h->orphan && !(AT(uint32_t, h->schedTask, T_FLAGS) & TF_KILL) && h->schedTick
        && r && AT(uint8_t *, r, R_TASK) == h->schedTask)
        AT(void *, h->schedTask, T_TICK) = h->schedTick;   /* the schedule continues from where it stopped */
    if (h->mode == MODE_HOLD) mp_log("npcs: villager %u released (%s)", h->chr, why);
    h->schedTask = NULL;
    h->schedTick = NULL;
}

static void __fastcall sched_parked(void *work) { (void)work; }

static void hold_begin(Hook *h, int player)
{
    uint8_t *a = h->actor, *r = record(h->chr), *t = r ? AT(uint8_t *, r, R_TASK) : NULL;
    h->holdX = AT(int32_t, a, A_X);
    h->holdY = AT(int32_t, a, A_Y);
    h->holdFace = player;
    if (t && AT(uint8_t *, t, T_WORK) == r && !(AT(uint32_t, t, T_FLAGS) & TF_KILL)) {
        void *tick = AT(void *, t, T_TICK);
        if (tick == RF4(NPC_RVA_NpcSchedule_Tick) || tick == RF4(NPC_RVA_NpcSchedule_TickActorBehavior)) {
            h->schedTask = t;
            h->schedTick = tick;
            AT(void *, t, T_TICK) = (void *)sched_parked;
        }
    }
    memset(a + A_VEL, 0, 12);
    ((ActorFn)RF4(NPC_RVA_Npc_FinalizeTeleportAndNotify))(a);   /* the game's "stop and stand" */
    mp_log("npcs: villager %u held for player %d (schedule %s)", h->chr, player + 1, h->schedTask ? "parked" : "not parked");
}

/* ---------------------------------------------------------------- the wrapped post-tick */

static int sample(int c, NpcState *out, float *animTime, uint32_t *stampA, int *bracketed);

/* ---------------------------------------------------------------- held items
 * A villager holds an item as the carrier of an item actor: actor +0x108 = the item (status 0x10),
 * stats (+0x130) +178 = its id, set by Npc_AttachHeldItem (+0x160450) from the schedule
 * (NpcSchedule_TickActiveBehavior, Npc_RollAndAttachContextualHeldItem with its own RNG roll,
 * NpcAction_Kind17_EatFood) and scripts. The local schedule keeps running on a mirror, so each PC put
 * items into a villager's hands at its own times. The authority sends the held id (NpcState
 * held_item); a following mirror whose villager holds another item (or none) has that one removed
 * and gets the authority's: Item_SpawnVisualTask (+0xE9A20) and Actor_BeginCarryingHeldEntityWithCloth
 * (+0xEBBC0), the game's own attach minus the carrier's tick and clip (the stream drives those). The
 * item's tick is then held_follow instead of Actor_TickHeldItem_FollowOrThrowOrDrop, whose slip and
 * throw paths are a player's: it only follows the carrier (as that tick's first lines do) and its node
 * callback draws it in the hands. Item_SpawnVisualTask sets discovered-item bits (a synced region) and
 * the gameplay RNG is saved around it. At most one change per villager every 20 ticks.
 * Lifetime: the item is spawned under the villager's own task (*actor), as the game's callers do
 * (Npc_RollAndAttachContextualHeldItem +0x2235D0, NpcAction_Kind17_EatFood +0x224C00,
 * NpcSchedule_TickActiveBehavior +0x22D960: Item_SpawnVisualTask(**(record +64), slot)), so it dies with
 * the villager. Its destroy (task +0x50, j_Actor_DestroyAndFreeResources from Item_SpawnVisualTask) is
 * wrapped (held_destroy) so this file knows while it lives; when the villager is destroyed (npc_destroy,
 * orphaned hooks too: a world teardown, a session left with Shift+F10) a still-living item gets
 * +0x108 = NULL first, so neither held_follow nor its sprite callback CarriedItem_TickSpriteFollowCarrier
 * (+0xEC520, which reads the carrier through item +0x108) touches the freed villager, and is marked for
 * destruction. Before 2026-10-21 it was a child of g_gameMainTask and outlived the villager. */
#define HELD_GAP 20
typedef void *(__fastcall *SpawnVisualFn)(void *parent, uint16_t *rec);
typedef void  (__fastcall *CarryFn)(void *item, void *carrier);

static int is_item(const uint8_t *e) { return e && (AT(uint32_t, e, A_STATUS) & 0x10) && !task_killed(e); }

static uint16_t held_id(const uint8_t *a)
{
    const uint8_t *e = AT(uint8_t *, a, 0x108);
    return is_item(e) ? (uint16_t)(AT(uint16_t, e, 380) & 0x7FF) : 0;
}

/* our items while they live: their original destroy (held_destroy removes the entry) */
static struct { uint8_t *item; DestroyFn orig; } s_held[MAX_HOOK];

static int held_live(const void *it)
{
    int i;
    if (!it) return -1;
    for (i = 0; i < MAX_HOOK; i++) if (s_held[i].item == it) return i;
    return -1;
}

static void __fastcall held_destroy(void *actor, void *arg)
{
    int i = held_live(actor);
    DestroyFn orig = (i >= 0 && s_held[i].orig) ? s_held[i].orig : (DestroyFn)RF4(NPC_RVA_Actor_DestroyAndFreeResources);
    if (i >= 0) { s_held[i].item = NULL; s_held[i].orig = NULL; }
    for (i = 0; i < MAX_HOOK; i++) if (s_hook[i].heldOurs == actor) s_hook[i].heldOurs = NULL;
    orig(actor, arg);
}

/* the carrier goes: a living item of ours lets go of it and is removed */
static void held_kill(uint8_t *it)
{
    if (held_live(it) < 0) return;
    AT(void *, it, 0x108) = NULL;
    if (!task_killed(it)) ((ActorFn)RF4(NPC_RVA_Task_MarkForDestruction))(it);
}

static int16_t __fastcall held_follow(void *actor)
{
    uint8_t *it = (uint8_t *)actor, *c = AT(uint8_t *, it, 0x108);
    if (!c || task_killed(c) || AT(uint8_t *, c, 0x108) != it) { ((ActorFn)RF4(NPC_RVA_Task_MarkForDestruction))(it); return 0; }
    memcpy(it + 100, it + A_X, 12);                   /* previous position, as the game's tick */
    memcpy(it + A_X, c + A_X, 12);                    /* x, y, depth */
    AT(uint32_t, it, 84) = AT(uint32_t, c, 84);       /* room */
    AT(uint32_t, it, 568) = (AT(uint32_t, it, 568) & ~4u) | (AT(uint32_t, c, 568) & 4u);
    return 0;
}

static void held_drop(uint8_t *a)
{
    uint8_t *e = AT(uint8_t *, a, 0x108), *st = AT(uint8_t *, a, 0x130);
    if (e && !task_killed(e)) ((ActorFn)RF4(NPC_RVA_Task_MarkForDestruction))(e);
    AT(void *, a, 0x108) = NULL;
    if (st) AT(uint16_t, st, 178) = 0;
}

/* leaving FOLLOW (or unhooked): an item put in its hands for the stream goes */
static void held_release(Hook *h)
{
    uint8_t *it = h->heldOurs;
    if (it && h->actor && !h->orphan && AT(uint8_t *, h->actor, 0x108) == it) held_drop(h->actor);
    /* local code rewrote the villager's +0x108 meanwhile: our item still lives (its +0x108 = the villager,
     * ticked by held_follow) and would outlive the villager; it goes too */
    else if (it && held_live(it) >= 0) held_kill(it);
    h->heldOurs = NULL;
}

static void held_sync(Hook *h, uint8_t *a, uint16_t want)
{
    uint8_t *e = AT(uint8_t *, a, 0x108), *task, *it, *st;
    uint16_t rec[14];
    uint8_t disc[160];
    uint64_t rng;
    int slot;
    if (want >= NG_ITEM_IDS) want = 0;                 /* an item id is 11 bits (Item_SpawnVisualTask: rec[0] & 0x7FF), and
                                                          secgame: below 0x454, the item tables' size */
    if (e && !is_item(e) && !task_killed(e)) return;   /* carrying something else (not an item): leave it */
    if (held_id(a) == want || s_tick - h->heldAt < HELD_GAP) return;
    h->heldAt = s_tick;
    if (AT(uint8_t *, a, 0x108)) held_drop(a);
    h->heldOurs = NULL;
    if (!want) return;
    for (slot = 0; slot < MAX_HOOK && s_held[slot].item; slot++) {}
    if (slot >= MAX_HOOK || !AT(void *, a, A_TASK)) return;   /* no room to track one more */
    memset(rec, 0, sizeof rec);
    rec[0] = (uint16_t)(want | 0x800);
    memcpy(disc, RF4(NPC_RVA_g_itemDiscoveredBitset), sizeof disc);
    rng = RF4V(uint64_t, NPC_RVA_g_mmixRandomState);
    task = (uint8_t *)((SpawnVisualFn)RF4(NPC_RVA_Item_SpawnVisualTask))(AT(void *, a, A_TASK), rec);   /* a child of the villager */
    RF4V(uint64_t, NPC_RVA_g_mmixRandomState) = rng;
    memcpy(RF4(NPC_RVA_g_itemDiscoveredBitset), disc, sizeof disc);
    if (!task || !(it = AT(uint8_t *, task, T_WORK))) return;
    s_held[slot].item = it;
    s_held[slot].orig = AT(DestroyFn, task, T_DESTROY);
    if (s_held[slot].orig == (DestroyFn)held_destroy) s_held[slot].orig = NULL;
    AT(void *, task, T_DESTROY) = (void *)held_destroy;
    ((CarryFn)RF4(NPC_RVA_Actor_BeginCarryingHeldEntity))(it, a);
    AT(void *, AT(uint8_t *, it, A_TASK), T_TICK) = (void *)held_follow;
    AT(void *, a, 0x108) = it;
    if ((st = AT(uint8_t *, a, 0x130)) != NULL) AT(uint16_t, st, 178) = want;
    h->heldOurs = it;
}

#define FOLLOW_BLEND     30              /* frames */
#define FOLLOW_BLEND_MAX (6 << 15)       /* 6 map tiles in Q12 world units: farther still snaps */
static void apply_follow(Hook *h, uint8_t *a)
{
    NpcState s;
    float animTime;
    uint32_t stampA;
    int bracketed;
    uint8_t *model = AT(uint8_t *, a, A_MODEL), *node = AT(uint8_t *, a, A_NODE);
    float rate;
    if (!sample(h->chr, &s, &animTime, &stampA, &bracketed)) return;
    __try { held_sync(h, a, s.held_item); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    memcpy(a + A_PREV, a + A_X, 8);
    /* A villager this PC drove until now (the host arrived: its stream takes over, npc_role) stood a little off
     * the stream's spot; snapped there, every villager on the map jumped (2026-10-30). The offset fades out over
     * FOLLOW_BLEND frames instead (a far one, another map's walk, still snaps). */
    if (!h->blendSet) {
        int32_t dx = AT(int32_t, a, A_X) - s.x, dy = AT(int32_t, a, A_Y) - s.y;
        h->blendSet = 1;
        if (dx > -FOLLOW_BLEND_MAX && dx < FOLLOW_BLEND_MAX && dy > -FOLLOW_BLEND_MAX && dy < FOLLOW_BLEND_MAX && (dx || dy)) {
            h->blendX = dx; h->blendY = dy; h->blendLeft = FOLLOW_BLEND;
        } else h->blendLeft = 0;
    }
    if (h->blendLeft) {
        h->blendLeft--;
        s.x += (int32_t)((int64_t)h->blendX * h->blendLeft / FOLLOW_BLEND);
        s.y += (int32_t)((int64_t)h->blendY * h->blendLeft / FOLLOW_BLEND);
    }
    AT(int32_t, a, A_X) = s.x;
    AT(int32_t, a, A_Y) = s.y;
    AT(int32_t, a, A_Z) = s.z;
    AT(int32_t, a, A_DEPTH) = s.depth;
    AT(uint16_t, a, A_FACING) = AT(uint16_t, a, A_FACING_TGT) = s.facing;
    AT(uint16_t, a, A_MODEL_YAW) = s.model_yaw;
    if (!model) return;
    /* a received file index: nsFileArchive_Load range-checks nothing (an index past the table bumps a
     * reference count outside it), and a non-clip file is no clip (puppet.c's check) */
    if (s.anim && s.anim < 0x8000 && s.anim != (uint16_t)AT(uint32_t, a, A_ANIM_ID) && charmodel_is_clip_file(s.anim)) {
        uint32_t cur = AT(uint32_t, a, A_ANIM_ID);
        void *arc = ((LoadFn)RF4(NPC_RVA_nsFileArchive_Load))(s.anim, 0x40, 0, 0);
        if (arc) {   /* +0x1D0 owns one ref: take the new one, give back the old (as the game's reset does) */
            AT(uint32_t, a, A_ANIM_ID) = s.anim;
            ((ApplyAnimFn)RF4(NPC_RVA_Actor_ApplyAnimArchiveToWidget))(model, arc);
            if (cur) ((ReleaseFn)RF4(NPC_RVA_nsFileArchive_Release))((int)cur, 0);
            keep_clip(h, s.anim);
            h->appliedStamp = 0;   /* write the time below */
        }
    }
    AT(uint32_t, a, A_ACTION_STATE) = s.action_state;
    if (node) {
        if (s.flags & NSF_LOOP) AT(uint32_t, node, N_FLAGS) |= N_LOOP;
        else AT(uint32_t, node, N_FLAGS) &= ~N_LOOP;
    }
    rate = s.rate_q8 / 256.0f;
    if (rate == 0.0f) rate = 1.0f / 1024;
    AT(float, model, M_RATE) = rate;
    /* the clip time is written while samples bracket the play clock, and once per new sample; between
     * samples of an idle villager (only changes are sent) the clip runs on by itself */
    if (bracketed || stampA != h->appliedStamp) {
        AT(float, model, M_TIME) = ng_clip_time(animTime) - rate;   /* the post-tick's advance lands on animTime (secgame: never a NaN) */
        h->appliedStamp = stampA;
    }
}

static void apply_hold(Hook *h, uint8_t *a)
{
    uint8_t *p = (h->holdFace >= 0 && h->holdFace != me()) ? (uint8_t *)puppet_actor(slot_of_player(h->holdFace)) : NULL;
    AT(int32_t, a, A_X) = h->holdX;
    AT(int32_t, a, A_Y) = h->holdY;
    if (p && !task_killed(p)) {
        uint16_t want = ((Atan2Fn)RF4(NPC_RVA_Math_Atan2_Q12))(AT(int32_t, p, A_X) - h->holdX, AT(int32_t, p, A_Y) - h->holdY);
        uint16_t f = AT(uint16_t, a, A_FACING);
        int16_t d = (int16_t)(want - f);
        if (d > TURN_STEP) d = TURN_STEP;
        if (d < -TURN_STEP) d = -TURN_STEP;
        AT(uint16_t, a, A_FACING) = (uint16_t)(f + d);
        AT(uint16_t, a, A_FACING_TGT) = want;
    }
}

/* ---------------------------------------------------------------- outfits (mirror)
 * Every PC dresses its villagers itself: the schedule calls Npc_SetOutfitFlagsAndApplyVariant (+0x227090)
 * at a spawn (NpcSchedule_TickActorSpawnAndPlace +0x22C2A9) and for the night clothes at home
 * (NpcAction_Kind15_SleepOrExitHome +0x224A7E), scripts call Actor_ApplyNpcOutfitVariant (+0xA49B0)
 * directly (ScriptVMOp_SetNpcOutfitVariantAndPersistBitsInRecord variant 3, Script_VMOp_SetActorOutfitVariant)
 * and effects 82/83 put everyone into swimsuits and back (Effects_DispatchById). The persistent choice is
 * record +52 bits 5..6, a synced field (npc_daily, SS_BITS), so a mirror whose bits the other PC already
 * set never runs the change itself (Kind15 tests the bits first) and keeps the old clothes on its actor.
 * The authority sends its actor's variant (+0x1E8); a FOLLOW villager wearing another one gets it through
 * Actor_ApplyNpcOutfitVariant, the actor-only path the script ops use (the record bits are not written
 * here): the game's own rules (gate actor +0x10 bit 3, per-character caps, the swimsuit-festival flag),
 * Resource_AttachToTask with the outfit's model, then the actor's +0x48 callback (Npc_FinalizeTeleportAndNotify
 * +0x15EB80: idle state and clip, which the stream overwrites on the next post-tick). A held item stays:
 * its sprite callback (CarriedItem_TickSpriteFollowCarrier +0xEC520) reads the carrier's node +0x18 and
 * +0x250 every frame. One change per villager every OUTFIT_GAP ticks; a refused variant is not asked for
 * again until the authority's changes. When this PC drives the villager again (no longer a mirror, or
 * nobody shares the world) the local choice is put back, unless the local game changed it since; a talk,
 * a scene here or a stale stream keep the authority's (no change of clothes in front of the player). */
static void outfit_apply(Hook *h, uint8_t *a, uint16_t v, const char *why)
{
    uint16_t was = AT(uint16_t, a, A_OUTFIT);
    int64_t ok = ((OutfitFn)RF4(NPC_RVA_Actor_ApplyNpcOutfitVariant))(a, v);
    h->appliedStamp = 0;   /* a new model: the clip time is written again */
    mp_log("npcs: villager %u outfit %u -> %u (%s)%s", h->chr, was, AT(uint16_t, a, A_OUTFIT), why, ok ? "" : ": refused by the game");
}

static void outfit_sync(Hook *h, uint8_t *a)
{
    NpcState s;
    float at;
    uint32_t st;
    int br;
    uint16_t cur = AT(uint16_t, a, A_OUTFIT), want;
    if (!s_okOutfit || !sample(h->chr, &s, &at, &st, &br) || !s.outfit) return;
    if (h->outfitOurs && cur != h->outfitOurs - 1) {   /* the local game dressed it since: its choice now */
        h->outfitLocal = cur;
        h->outfitOurs = 0;
        h->outfitReq = 0;
    }
    want = (uint16_t)(s.outfit - 1);
    if (cur == want || h->outfitReq == s.outfit) return;
    if (s_tick - h->followAt < OUTFIT_SETTLE || s_tick - h->outfitAt < OUTFIT_GAP) return;
    if (AT(uint32_t, a, A_STATUS) & 0x8000) return;    /* being carried (Npc_FinalizeTeleportAndNotify's carry branch) */
    h->outfitAt = s_tick;
    h->outfitReq = s.outfit;
    if (!h->outfitOurs) h->outfitLocal = cur;
    outfit_apply(h, a, want, "the authority's");
    h->outfitOurs = (uint8_t)(AT(uint16_t, a, A_OUTFIT) + 1);
}

/* this PC drives the villager again: the local outfit back (not during a scene of this PC's own) */
static void outfit_restore(Hook *h, uint8_t *a)
{
    uint16_t cur;
    if (!h->outfitOurs) return;
    cur = AT(uint16_t, a, A_OUTFIT);
    if (cur == h->outfitOurs - 1 && cur != h->outfitLocal && s_okOutfit && !(AT(uint32_t, a, A_STATUS) & 0x8000))
        outfit_apply(h, a, h->outfitLocal, "back to this PC's");
    h->outfitOurs = 0;
    h->outfitReq = 0;
}

static void __fastcall npc_posttick(void *actor)
{
    uint8_t *a = (uint8_t *)actor;
    Hook *h = hook_of(a);
    ActorFn orig = (ActorFn)((h && h->origPost) ? h->origPost : RF4(NPC_RVA_Actor_PostTickEnvironmental));
    if (!h || h->orphan || task_killed(a) || (AT(uint32_t, a, A_STATUS) & SF_PARTY)) { orig(actor); return; }
    switch (h->mode) {
    case MODE_HIDE: {   /* invisible and inert: no node sync, no body or interaction volume, no motion */
        uint8_t *node = AT(uint8_t *, a, A_NODE);
        memset(a + A_VEL, 0, 12);
        memset(a + A_DRIFT, 0, 12);
        if (node) AT(uint32_t, node, N_FLAGS) |= 1;
        return;
    }
    case MODE_FOLLOW:   /* the game's task tick: a fault here would end the game */
        memset(a + A_VEL, 0, 12);
        memset(a + A_DRIFT, 0, 12);
        __try { apply_follow(h, a); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        break;
    case MODE_HOLD:
        memset(a + A_VEL, 0, 12);
        memset(a + A_DRIFT, 0, 12);
        __try { apply_hold(h, a); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        break;
    default:
        break;
    }
    orig(actor);
}

static void __fastcall npc_destroy(void *actor, void *arg);

static void held_release(Hook *h);

static void unhook(Hook *h, const char *why)
{
    uint8_t *t = h->task;
    hold_end(h, why);
    __try { held_release(h); } __except (EXCEPTION_EXECUTE_HANDLER) { h->heldOurs = NULL; }
    if (!h->orphan && h->outfitOurs && town_actor(h->chr) == h->actor && !mp_local_scene(0)) {
        __try { outfit_restore(h, h->actor); } __except (EXCEPTION_EXECUTE_HANDLER) { h->outfitOurs = 0; }
    }
    if (!h->orphan && h->forcedNear && !h->hadNear && h->actor) AT(uint32_t, h->actor, A_CONTROL) &= ~0x40u;
    h->forcedNear = 0;
    if (!h->orphan && t && !(AT(uint32_t, t, T_FLAGS) & TF_KILL)) {
        if (h->mode == MODE_HIDE) {
            uint8_t *node = AT(uint8_t *, h->actor, A_NODE);
            if (node && !(AT(uint32_t, h->actor, A_CONTROL) & 4)) AT(uint32_t, node, N_FLAGS) &= ~1u;   /* the next sync shows it */
        }
        if (AT(void *, t, T_POST_TICK) == (void *)npc_posttick) AT(void *, t, T_POST_TICK) = h->origPost;
        if (AT(void *, t, T_DESTROY) == (void *)npc_destroy) AT(void *, t, T_DESTROY) = (void *)h->origDestroy;
    }
    release_clips(h);
    if (!h->orphan && t && (AT(uint32_t, t, T_FLAGS) & TF_KILL) && AT(void *, t, T_DESTROY) == (void *)npc_destroy) {
        h->orphan = 1;   /* its destroy is pending: keep the entry so npc_destroy calls the original */
        return;
    }
    memset(h, 0, sizeof *h);
}

static void __fastcall npc_destroy(void *actor, void *arg)
{
    Hook *h = hook_of(actor);
    DestroyFn orig = (h && h->origDestroy) ? h->origDestroy : (DestroyFn)RF4(NPC_RVA_Actor_DestroyAndFreeResources);
    int i;
    /* every living item of ours carried by this villager lets go first, also one that is no longer
     * h->heldOurs (the villager's +0x108 was rewritten by local code while it lived) */
    for (i = 0; i < MAX_HOOK; i++) {
        uint8_t *it = s_held[i].item;
        if (it && AT(void *, it, 0x108) == actor) { __try { held_kill(it); } __except (EXCEPTION_EXECUTE_HANDLER) {} }
    }
    if (h) {
        uint8_t *t = h->task;
        __try { held_kill(h->heldOurs); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        h->heldOurs = NULL;
        hold_end(h, "destroyed");
        if (t && !h->orphan) {   /* the originals back before the original tears the task down */
            AT(void *, t, T_POST_TICK) = h->origPost;
            AT(void *, t, T_DESTROY) = (void *)h->origDestroy;
        }
        release_clips(h);
        memset(h, 0, sizeof *h);
    }
    orig(actor, arg);
}

static Hook *hook_actor(uint8_t *a, int c)
{
    uint8_t *t = AT(uint8_t *, a, A_TASK);
    Hook *h = hook_of(a);
    int i;
    if (h && h->orphan) { memset(h, 0, sizeof *h); h = NULL; }   /* a stale orphan with the same address */
    if (h) return h;
    if (!t) return NULL;
    for (i = 0; i < MAX_HOOK && !h; i++) if (!s_hook[i].actor) h = &s_hook[i];
    for (i = 0; i < MAX_HOOK && !h; i++) if (s_hook[i].orphan) { h = &s_hook[i]; memset(h, 0, sizeof *h); }
    if (!h) return NULL;
    h->actor = a;
    h->task = t;
    h->chr = (uint8_t)c;
    h->mode = MODE_PASS;
    h->holdFace = -1;
    h->origPost = AT(void *, t, T_POST_TICK);
    if (h->origPost == (void *)npc_posttick) h->origPost = RF4(NPC_RVA_Actor_PostTickEnvironmental);
    h->origDestroy = AT(DestroyFn, t, T_DESTROY);
    if (h->origDestroy == (DestroyFn)npc_destroy || !h->origDestroy) h->origDestroy = (DestroyFn)RF4(NPC_RVA_Actor_DestroyAndFreeResources);
    AT(void *, t, T_POST_TICK) = (void *)npc_posttick;
    AT(void *, t, T_DESTROY) = (void *)npc_destroy;
    return h;
}

/* the game may install another post-tick on the actor (none known for villagers): wrap that one */
static void hook_refresh(Hook *h)
{
    uint8_t *t = h->task;
    if (!t || h->orphan || (AT(uint32_t, t, T_FLAGS) & TF_KILL)) return;
    if (AT(void *, t, T_POST_TICK) != (void *)npc_posttick) {
        h->origPost = AT(void *, t, T_POST_TICK);
        AT(void *, t, T_POST_TICK) = (void *)npc_posttick;
    }
    if (AT(void *, t, T_DESTROY) != (void *)npc_destroy) {
        h->origDestroy = AT(DestroyFn, t, T_DESTROY);
        AT(void *, t, T_DESTROY) = (void *)npc_destroy;
    }
}

static const char *s_modeWhy = "";   /* modes_tick: why a villager is hidden (for the log) */

static void set_mode(Hook *h, int mode, int holdFor)
{
    if (h->mode == mode && (mode != MODE_HOLD || h->holdFace == holdFor)) return;
    if (h->mode == MODE_HOLD) hold_end(h, mode == MODE_PASS ? "talk over" : "mode change");
    if (h->mode == MODE_FOLLOW) { __try { held_release(h); } __except (EXCEPTION_EXECUTE_HANDLER) { h->heldOurs = NULL; } }
    if (h->mode == MODE_HIDE && mode != MODE_HIDE) {
        uint8_t *node = AT(uint8_t *, h->actor, A_NODE);
        if (node && !(AT(uint32_t, h->actor, A_CONTROL) & 4)) AT(uint32_t, node, N_FLAGS) &= ~1u;
    }
    if (mode == MODE_HOLD) hold_begin(h, holdFor);
    if (mode == MODE_FOLLOW) { h->appliedStamp = 0; h->followAt = s_tick; h->outfitReq = 0; h->blendSet = 0; }
    if ((h->mode == MODE_HIDE) != (mode == MODE_HIDE))
        mp_log("npcs: villager %u %s%s", h->chr, mode == MODE_HIDE ? "hidden here: " : "shown again", mode == MODE_HIDE ? s_modeWhy : "");
    h->mode = mode;
}

/* Actor_RecomputePerFrameVisibilityFlags (+0x9FA70) sets control 0x20000000 (outside the player's
 * +-200 x +-120 unit box) and the actor stops; control 0x40 skips the test (and the u16 timer +0x38
 * it decrements, done here instead). The authority keeps its villagers near another player's puppet
 * running. */
static int near_puppet(const uint8_t *a)
{
    int k;
    for (k = 1; k <= PUPPET_MAX_PEERS; k++) {
        uint8_t *p = (uint8_t *)puppet_actor(k);
        int32_t dx, dy;
        if (!p || task_killed(p)) continue;
        dx = (AT(int32_t, a, A_X) - AT(int32_t, p, A_X)) >> 12;
        dy = (AT(int32_t, a, A_Y) - AT(int32_t, p, A_Y)) >> 12;
        if (dx > -200 && dx < 200 && dy > -120 && dy < 120) return 1;
    }
    return 0;
}

static void set_near(Hook *h, int isNear)
{
    uint8_t *a = h->actor;
    if (isNear && !h->forcedNear) {
        h->hadNear = (AT(uint32_t, a, A_CONTROL) & 0x40) != 0;
        AT(uint32_t, a, A_CONTROL) |= 0x40;
        h->forcedNear = 1;
    } else if (!isNear && h->forcedNear) {
        if (!h->hadNear) AT(uint32_t, a, A_CONTROL) &= ~0x40u;
        h->forcedNear = 0;
    }
    if (h->forcedNear && !h->hadNear && AT(uint16_t, a, 0x38)) AT(uint16_t, a, 0x38)--;
}

static void unhook_all(const char *why)
{
    int i;
    for (i = 0; i < MAX_HOOK; i++) if (s_hook[i].actor && !s_hook[i].orphan) unhook(&s_hook[i], why);
}

/* ---------------------------------------------------------------- mirror stream */

static void stream_reset(int src)
{
    int c;
    for (c = 0; c < NPC_CHARS; c++) { memset(s_chr[c].ring, 0, sizeof s_chr[c].ring); s_chr[c].absentSince = 0; }
    s_src = src;
    s_srcSince = s_tick;
    s_haveNewest = 0;
    s_playValid = 0;
    s_rosterValid = 0;
    s_roster = 0;
    s_nmev = 0;
    s_evValid = 0;
}

static void clock_step(double *play, int *playValid, AdaptDelay *ad, uint32_t newest)
{
    double target, err;
    if (ad->d <= 0) ad_reset(ad, INTERP_DELAY);
    target = (double)newest - ad->d;
    if (!*playValid) { *play = target; *playValid = 1; return; }
    *play += 1.0;
    err = target - *play;
    if (err > 30.0 || err < -30.0) *play = target;
    else *play += err * 0.05;
    ad_note(ad, (double)newest - *play, DELAY_LO, DELAY_HI);
    if (*play > (double)newest) *play = (double)newest;
}

static void advance_clock(void)
{
    if (s_haveNewest) clock_step(&s_play, &s_playValid, &s_ad, s_newest);
}

/* A = the newest sample at or before the play clock (else the oldest), B = the next one. */
static int sample_ring(const Ent *ring, double play, int playValid, NpcState *out, float *animTime, uint32_t *stampA, int *bracketed);

/* villager c as the stream this PC follows it from: the scene owner's cast stream (castSrc), else the
 * place authority's */
static int sample(int c, NpcState *out, float *animTime, uint32_t *stampA, int *bracketed)
{
    int p;
    if (c <= 0 || c >= NPC_CHARS) return 0;
    p = s_chr[c].castSrc;
    if (p >= 0 && p < 4 && s_chr[c].cringSrc == p)
        return sample_ring(s_chr[c].cring, s_cc[p].play, s_cc[p].playValid, out, animTime, stampA, bracketed);
    return sample_ring(s_chr[c].ring, s_play, s_playValid, out, animTime, stampA, bracketed);
}

static int sample_ring(const Ent *ring, double play, int playValid, NpcState *out, float *animTime, uint32_t *stampA, int *bracketed)
{
    const Ent *A = NULL, *B = NULL;
    int i;
    float t;
    if (!playValid) return 0;
    for (i = 0; i < RING; i++) {
        const Ent *e = &ring[i];
        if (!e->have) continue;
        if ((double)e->stamp <= play) { if (!A || (int32_t)(e->stamp - A->stamp) > 0) A = e; }
        else if (!B || (int32_t)(e->stamp - B->stamp) < 0) B = e;
    }
    *bracketed = 0;
    if (!A) { A = B; B = NULL; }
    if (!A) return 0;
    *out = A->s;
    *animTime = A->s.anim_time;
    *stampA = A->stamp;
    if (!B) return 1;
    t = (float)((play - (double)A->stamp) / (double)(B->stamp - A->stamp));
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    *bracketed = 1;
    if (abs(B->s.x - A->s.x) > TELEPORT_Q12 || abs(B->s.y - A->s.y) > TELEPORT_Q12) {
        if (t >= 0.5f) { *out = B->s; *animTime = B->s.anim_time; *stampA = B->stamp; }
        return 1;
    }
    if (t >= 0.5f) *out = B->s;
    out->x = A->s.x + (int32_t)((float)(B->s.x - A->s.x) * t);
    out->y = A->s.y + (int32_t)((float)(B->s.y - A->s.y) * t);
    out->z = A->s.z + (int32_t)((float)(B->s.z - A->s.z) * t);
    out->depth = A->s.depth + (int32_t)((float)(B->s.depth - A->s.depth) * t);
    out->facing = (uint16_t)(A->s.facing + (int16_t)((float)(int16_t)(B->s.facing - A->s.facing) * t));
    if (A->s.anim == B->s.anim && B->s.anim_time >= A->s.anim_time) *animTime = A->s.anim_time + (B->s.anim_time - A->s.anim_time) * t;
    else *animTime = (t >= 0.5f) ? B->s.anim_time : A->s.anim_time;
    return 1;
}

/* The villagers' role on this place. The monsters' authority is whoever simulates the place (often the player
 * who arrived first), but each PC plans its villagers' days with its own random rolls, so a guest's villagers
 * stood on other maps than the host's: a guest that reached a map first had the host spawn the guest's
 * villagers there and drop them again on the next map, and every player saw them jump (2026-10-30). The host's
 * world is the one that is saved: wherever the host is, its villagers are shown (the host streams them even as
 * a monster mirror, a guest follows the host's stream). Without the host on the place, the monsters' role. */
static int npc_role(int *streamFrom)
{
    int sf = -1, r = monsters_place_role(&sf);
    if (r != 0) {
        if (me() == 0) { r = 1; sf = -1; }
        else if (monsters_peer_here(0)) { r = 2; sf = 0; }
    }
    if (streamFrom) *streamFrom = sf;
    return r;
}

static int stream_fresh(void) { return s_src >= 0 && s_haveNewest && s_tick - s_lastRx < STREAM_FRESH; }

/* ---------------------------------------------------------------- scene cast: a claimant's stream (receiver)
 * The player whose scene owns villagers on this place sends them (NK_STATES with cast = 1) when it is not
 * the place authority: its own tick clock, a roster of the villagers it has here. Kept apart from the
 * authority's (cring, s_cc[from]); modes_tick follows a villager from it while the host names that player
 * its owner. */
static int cast_fresh(int p) { return p >= 0 && p < 4 && s_cc[p].haveNewest && s_tick - s_cc[p].lastRx < STREAM_FRESH; }

static void on_cast(int from, const NpcStatesHead *hd, const NpcState *st, int count)
{
    CastClk *k;
    int i, c;
    if (from < 0 || from >= 4 || from == me()) return;
    k = &s_cc[from];
    if (!k->haveNewest || s_tick - k->lastRx >= STREAM_FRESH || (int32_t)(hd->tick - k->newest) < -600) {
        memset(k, 0, sizeof *k);   /* a new (or restarted) stream */
        k->since = s_tick;
        for (c = 1; c < NPC_CHARS; c++) if (s_chr[c].cringSrc == from) { memset(s_chr[c].cring, 0, sizeof s_chr[c].cring); s_chr[c].cAbsentSince = 0; }
    }
    if (!k->haveNewest || (int32_t)(hd->tick - k->newest) > 0) { k->newest = hd->tick; k->haveNewest = 1; }
    k->lastRx = s_tick;
    k->roster = hd->roster;
    k->rosterValid = 1;
    for (c = 1; c < NPC_CHARS; c++) {
        if (s_chr[c].cringSrc != from) continue;
        if (k->roster & (1ull << c)) s_chr[c].cAbsentSince = 0;
        else if (!s_chr[c].cAbsentSince) s_chr[c].cAbsentSince = s_tick ? s_tick : 1;
    }
    for (i = 0; i < count; i++) {
        Ent *slot = NULL, *ring;
        int j;
        c = st[i].char_id;
        if (c <= 0 || c >= NPC_CHARS) continue;
        if (s_chr[c].cringSrc != from) {   /* another claimant's samples: start over */
            memset(s_chr[c].cring, 0, sizeof s_chr[c].cring);
            s_chr[c].cringSrc = (int8_t)from;
            s_chr[c].cAbsentSince = 0;
        }
        ring = s_chr[c].cring;
        for (j = 0; j < RING; j++) if (ring[j].have && ring[j].stamp == hd->tick) { slot = &ring[j]; break; }
        for (j = 0; j < RING && !slot; j++) if (!ring[j].have) slot = &ring[j];
        if (!slot) {
            slot = &ring[0];
            for (j = 1; j < RING; j++) if ((int32_t)(ring[j].stamp - slot->stamp) < 0) slot = &ring[j];
        }
        slot->stamp = hd->tick;
        slot->have = 1;
        slot->s = st[i];
    }
}

static void on_states(int from, const uint8_t *msg, int len)
{
    const NpcMsgHdr *h = (const NpcMsgHdr *)msg;
    const NpcStatesHead *hd = (const NpcStatesHead *)(msg + sizeof *h);
    const NpcState *st = (const NpcState *)(msg + sizeof *h + sizeof *hd);
    int i, c, streamFrom = -1;
    if (len < (int)(sizeof *h + sizeof *hd) || len < (int)(sizeof *h + sizeof *hd) + h->count * (int)sizeof(NpcState)) return;
    if (hd->cast) { on_cast(from, hd, st, h->count); return; }
    if (npc_role(&streamFrom) != 2 || from != streamFrom) return;   /* only the place's villager authority */
    if (from != s_src) stream_reset(from);
    if (s_haveNewest && (int32_t)(hd->tick - s_newest) < -600) stream_reset(from);   /* the authority restarted its clock */
    if (!s_haveNewest || (int32_t)(hd->tick - s_newest) > 0) { s_newest = hd->tick; s_haveNewest = 1; }
    s_lastRx = s_tick;
    s_roster = hd->roster;
    s_rosterValid = 1;
    for (c = 1; c < NPC_CHARS; c++) {
        if (s_roster & (1ull << c)) s_chr[c].absentSince = 0;
        else if (!s_chr[c].absentSince) s_chr[c].absentSince = s_tick ? s_tick : 1;
    }
    for (i = 0; i < h->count; i++) {
        Ent *slot = NULL;
        int k;
        c = st[i].char_id;
        if (c <= 0 || c >= NPC_CHARS) continue;
        for (k = 0; k < RING; k++) {   /* a duplicate stamp, a free entry, else the oldest */
            Ent *e = &s_chr[c].ring[k];
            if (e->have && e->stamp == hd->tick) { slot = e; break; }
        }
        for (k = 0; k < RING && !slot; k++) if (!s_chr[c].ring[k].have) slot = &s_chr[c].ring[k];
        if (!slot) {
            slot = &s_chr[c].ring[0];
            for (k = 1; k < RING; k++) if ((int32_t)(s_chr[c].ring[k].stamp - slot->stamp) < 0) slot = &s_chr[c].ring[k];
        }
        slot->stamp = hd->tick;
        slot->have = 1;
        slot->s = st[i];
    }
    /* the authority's greetings and chats: each comes NEV_SENDS times; take the ones newer than the last */
    if (hd->events && len >= (int)(sizeof *h + sizeof *hd) + h->count * (int)sizeof(NpcState) + hd->events * (int)sizeof(NpcEvent)) {
        const NpcEvent *ev = (const NpcEvent *)(st + h->count);
        for (i = 0; i < hd->events && i < NPC_MAX_EVENTS; i++) {
            if (s_evValid && (int16_t)(ev[i].seq - s_evLast) <= 0) continue;
            s_evLast = ev[i].seq;
            s_evValid = 1;
            if (s_nmev == NEV_QUEUE) { memmove(s_mev, s_mev + 1, sizeof s_mev[0] * (NEV_QUEUE - 1)); s_nmev--; s_evSkipped++; }
            s_mev[s_nmev++] = ev[i];
        }
    }
}

/* ---------------------------------------------------------------- greetings and chats
 * The schedule task's tick NpcSchedule_TickActorBehavior (+0x22B580) runs, for a villager standing free,
 * NpcAi_TickProximityGreeting (+0x22C7E0, call at +0x22B7EA: the player walks up -> greeting voice, a
 * gesture, the daily emote by friendship, a turn toward the player), Npc_TickSocialChatWithNearbyNpc
 * (+0x22F030, at +0x22B811: another villager within 0x30 -> turn to it, gesture, emote, voice, record
 * +2/+3 the partner) and NpcAi_TickNpcToNpcGreetingAndTimeVoice (+0x22CA60, at +0x22B819: a time-of-day
 * voice); its daily navigation runs NpcSchedule_TickActiveBehavior (record +240, +0x22D960), which at a
 * schedule spot runs NpcAi_ScanForNearbyVillagerAndReact (+0x22EE40, at +0x22D9EA: the same chat). All
 * four roll the gameplay RNG and look at this PC's own player and villagers, so every PC started its
 * own greetings and chats. The streamed clip and facing already carry the authority's gestures and
 * turns; its voices and emote balloons do not.
 * Mirror: for a villager in FOLLOW or HIDE the four calls are skipped (the chat ones return 0 with
 * record +2 = 0: their own "nobody near" path), so nothing starts locally; in PASS (this player talks
 * with it, a scene here, a stale stream, not a mirror) they run as before. Exception (greet_hook): the
 * proximity greeting of this PC's own player runs for a FOLLOW villager the authority has not busy, minus
 * its gesture.
 * Authority: while one of the four runs (s_capRec), its Sfx_PlayAtWorldPos calls (k_sfxSites) and
 * Actor_ShowEmote calls (k_emoteSites) are queued as NpcEvents (voice id, emote icon) and ride in the
 * next NEV_SENDS NK_STATES; a mirror plays each once, when its play clock reaches the event's tick, on
 * its villager if that one is in FOLLOW (Sfx_PlayAtWorldPos at its position, Actor_ShowEmote: the same
 * calls, so the same sound and balloon lifetime). */
typedef void  (__fastcall *RecFn)(uint8_t *rec);
typedef char  (__fastcall *RecChFn)(uint8_t *rec);
typedef void *(__fastcall *SfxFn)(uint32_t id, int x, int y, float vol);
typedef void  (__fastcall *EmoteFn)(void *actor, int icon);

/* mirror: this villager's local greetings and chats stay off (it follows the authority, or is hidden here) */
static int chat_quiet(const uint8_t *rec)
{
    Hook *h;
    if (!s_ok || !rec) return 0;
    h = hook_of(AT(uint8_t *, rec, R_ACTOR));
    if (!h || h->orphan || (h->mode != MODE_FOLLOW && h->mode != MODE_HIDE)) return 0;
    s_chatQuiet++;
    return 1;
}

#define CAP_RUN(call) do { uint8_t *prev_ = s_capRec; s_capRec = rec; call; s_capRec = prev_; } while (0)

/* mirror: the authority has this villager busy with a player (a talk or a hold: NSF_BUSY), or no sample */
static int streamed_busy(int c)
{
    NpcState s;
    float at;
    uint32_t st;
    int br;
    return !sample(c, &s, &at, &st, &br) || (s.flags & NSF_BUSY);
}

/* The proximity greeting is the one of the four that is about this PC's own player (Monster_DistanceToTarget
 * from the villager to g_playerActor < 0x40): a mirror's player walking up to a followed villager was greeted
 * nowhere (the authority greets only its own player). Mirror, FOLLOW, not busy on the authority: the greeting
 * runs here for this PC's player with its voice and emote balloon (Sfx_PlayAtWorldPos, Actor_ShowEmote: local,
 * nothing is sent) but without its gesture: Npc_PlayActionId (call at +0x22C9D3, greet_act) would start an
 * action the stream overwrites on the next post-tick, and the reaction it leaves in the record (+216 = 2 turn
 * toward the player, +212 = 60 frames of no stepping) is put back. The latches it sets (record +48 bit 2 "in
 * range", 0x20000 "greeted this approach", +52 0x4000 "daily emote shown") are the game's own, as when this PC
 * drives the villager. */
static void __fastcall greet_hook(uint8_t *rec)
{
    Hook *h;
    uint16_t delay;
    uint8_t react, *prev;
    uint32_t was;
    if (!chat_quiet(rec)) { CAP_RUN(((RecFn)RF4(NPC_RVA_NpcAi_TickProximityGreeting))(rec)); return; }
    h = hook_of(AT(uint8_t *, rec, R_ACTOR));
    if (!s_okGreetLocal || !h || h->orphan || h->mode != MODE_FOLLOW || streamed_busy(h->chr)) return;
    delay = AT(uint16_t, rec, R_MOVE_DELAY);
    react = rec[R_REACTION];
    was = AT(uint32_t, rec, R_FLAGS48);
    prev = s_greetLocal;
    s_greetLocal = rec;
    ((RecFn)RF4(NPC_RVA_NpcAi_TickProximityGreeting))(rec);
    s_greetLocal = prev;
    AT(uint16_t, rec, R_MOVE_DELAY) = delay;
    rec[R_REACTION] = react;
    if (!(was & 2) && (AT(uint32_t, rec, R_FLAGS48) & 2)) s_greetLocalN++;   /* this PC's player came into range */
}

typedef int64_t (__fastcall *ActFn)(uint32_t c, int64_t act, uint32_t flag);
static int64_t __fastcall greet_act(uint32_t c, int64_t act, uint32_t flag)
{
    if (s_greetLocal) return 0;   /* mirror: the stream drives this villager's body */
    return ((ActFn)RF4(NPC_RVA_Npc_PlayActionId))(c, act, flag);
}
static void __fastcall npc_greet_hook(uint8_t *rec)
{
    if (chat_quiet(rec)) return;
    CAP_RUN(((RecFn)RF4(NPC_RVA_NpcAi_TickNpcToNpcGreeting))(rec));
}
static char __fastcall chat_hook(uint8_t *rec)
{
    char r;
    if (chat_quiet(rec)) { rec[2] = 0; return 0; }
    CAP_RUN(r = ((RecChFn)RF4(NPC_RVA_Npc_TickSocialChatWithNearbyNpc))(rec));
    return r;
}
static char __fastcall scan_hook(uint8_t *rec)
{
    char r;
    if (chat_quiet(rec)) { rec[2] = 0; return 0; }
    CAP_RUN(r = ((RecChFn)RF4(NPC_RVA_NpcAi_ScanForNearbyVillager))(rec));
    return r;
}

/* authority: queue one event of the villager whose greeting/chat runs now */
static void cap_event(uint8_t kind, uint32_t value)
{
    uint8_t *rec = s_capRec;
    int c;
    if (!rec || s_role != 1 || mp_map_others() <= 0) return;
    c = rec[0];
    if (c <= 0 || c >= NPC_CHARS || !town_actor(c) || remote_party(c)) return;
    if (s_naev == NEV_QUEUE) { memmove(s_aev, s_aev + 1, sizeof s_aev[0] * (NEV_QUEUE - 1)); s_naev--; }
    memset(&s_aev[s_naev], 0, sizeof s_aev[0]);
    s_aev[s_naev].e.char_id = (uint8_t)c;
    s_aev[s_naev].e.kind = kind;
    s_aev[s_naev].e.seq = ++s_evSeq;
    s_aev[s_naev].e.value = value;
    s_aev[s_naev].e.tick = s_tick;
    s_naev++;
}

static void *__fastcall cap_sfx(uint32_t id, int x, int y, float vol)
{
    if (s_capRec && id) cap_event(NEV_VOICE, id);
    return ((SfxFn)RF4(NPC_RVA_Sfx_PlayAtWorldPos))(id, x, y, vol);
}

static void __fastcall cap_emote(void *actor, int icon)
{
    if (s_capRec && icon > 0 && actor == AT(void *, s_capRec, R_ACTOR)) cap_event(NEV_EMOTE, (uint32_t)icon);
    ((EmoteFn)RF4(NPC_RVA_Actor_ShowEmote))(actor, icon);
}

/* Emote balloons (Actor_ShowEmote +0xA52E0): actor +0x140 = the icon, +0x23C bit 0x20 = taken down; each one is
 * an action task (ActionConstructor_EmotionIcon +0xC6920, action 0x8F) whose sprite tick
 * (VfxAction_SpawnPrimarySprite_Tick +0xC7240) ends a looping icon only when that bit rises or +0x140 changes,
 * and draws it at the actor's position whether or not the actor's node is shown. So a balloon put up on a
 * mirror (the authority's greeting replayed by events_tick, or this PC's own greeting of a followed villager)
 * stayed when the authority took its own down (that call is not an event: nothing was sent), and one over a
 * villager the sync then hid floated in the air on its own. emote_up: a balloon is up; emote_down: the game's
 * own "take it down" (Actor_ShowEmote(actor, 0)). */
static int emote_up(const uint8_t *a) { return a && AT(uint32_t, a, A_EMOTE) && !(AT(uint32_t, a, A_CONTROL2) & 0x20); }
static void emote_down(Hook *h, uint8_t *a, const char *why)
{
    uint32_t icon = AT(uint32_t, a, A_EMOTE);
    ((EmoteFn)RF4(NPC_RVA_Actor_ShowEmote))(a, 0);
    h->emoteOffAt = 0;
    mp_log("npcs: villager %u: emote balloon %u taken down (%s)", h->chr, icon, why);
}

/* authority (auth_send): the queued events into the message, each NEV_SENDS times; returns the count */
static int auth_events(NpcEvent *dst)
{
    int i, k = 0, n = 0;
    for (i = 0; i < s_naev; i++) {
        if (s_tick - s_aev[i].e.tick > NEV_STALE) continue;   /* not sent in time (a fade): dropped */
        if (k < NPC_MAX_EVENTS) { dst[k++] = s_aev[i].e; s_aev[i].sends++; }
        if (s_aev[i].sends < NEV_SENDS) s_aev[n++] = s_aev[i];
    }
    s_naev = n;
    return k;
}

/* mirror: play the authority's events whose tick the play clock has reached */
static void events_tick(int fok)
{
    int i, n = 0;
    for (i = 0; i < s_nmev; i++) {
        const NpcEvent *e = &s_mev[i];
        uint8_t *a;
        Hook *h;
        if (!s_playValid || (double)e->tick > s_play) { s_mev[n++] = *e; continue; }   /* not yet */
        a = (fok && s_play - (double)e->tick <= NEV_STALE) ? town_actor(e->char_id) : NULL;
        h = a ? hook_of(a) : NULL;
        if (!h || h->orphan || h->mode != MODE_FOLLOW) { s_evSkipped++; continue; }
        __try {
            if (e->kind == NEV_VOICE) ((SfxFn)RF4(NPC_RVA_Sfx_PlayAtWorldPos))(e->value, AT(int32_t, a, A_X), AT(int32_t, a, A_Y), 1.0f);
            else if (e->kind == NEV_EMOTE && e->value < 64) ((EmoteFn)RF4(NPC_RVA_Actor_ShowEmote))(a, (int)e->value);
            s_evPlayed++;
        } __except (EXCEPTION_EXECUTE_HANDLER) { s_evSkipped++; }
    }
    s_nmev = n;
    if (s_tick - s_evLogAt >= 1800 && (s_evPlayed || s_evSkipped || s_chatQuiet || s_greetLocalN)) {
        mp_log("npcs: greetings/chats: %u of the authority's played here, %u dropped, %u local starts skipped, %u greetings of my player here (last 30 s)",
               s_evPlayed, s_evSkipped, s_chatQuiet, s_greetLocalN);
        s_evPlayed = s_evSkipped = s_chatQuiet = s_greetLocalN = 0;
        s_evLogAt = s_tick;
    }
}

/* ---------------------------------------------------------------- "is X here" script checks
 * Villager talks ask whether other villagers are around before a joint line: IsNpcGroupPresentNearby
 * (ops 240/241, 2604 uses in the shipped talk banks), IsNpcGroupFreeToComment (257/258, 2807),
 * IsNpcOnPlayerMap (338, 1093), IsNpcActorPresent (282). They test the record's actor (+64) or its room
 * (Npc_GetCurrentScheduleId +0x227230: actor +84, else record +188), so a town copy hidden here (MODE_HIDE:
 * the authority does not have it on this map, or another player has it) still counted, and the talk
 * addressed an invisible villager. The handlers are wrapped in g_sceneActionHandlerTable: after the
 * original, a result of 1 becomes 0 when a villager it asked about is hidden here. Only while no scene of
 * this PC's own runs (mp_local_scene(0): a plain villager talk, primary banks < 48 or > 224): a scene here
 * puts every villager into PASS (shown), so there they count as before. Only 1 -> 0, never the reverse;
 * id 0 is the spouse in 257/258/338 (resolved as they do, spouse_id) and no villager in 240/241/282. The
 * map-id answers (op 338's vm +68, ops 226-228 and 339) come from another PC's view for a villager hidden
 * here (rooms_swap, below). */
typedef char (__fastcall *OpFn)(void *ctx, uint8_t *vm);
static OpFn s_hereOrig[sizeof k_hereOps / sizeof k_hereOps[0]];
static uint32_t s_hereLogAt;

/* script argument k as the handlers read it: n = vm +52, args = vm +40, count = args[n-1], arg k = args[n-2k-3] */
static int op_arg(const uint8_t *vm, uint32_t k, uint32_t *out)
{
    uint32_t n = AT(uint32_t, vm, 52), cnt;
    const uint32_t *args = AT(const uint32_t *, vm, 40);
    if (!n || !args) return 0;
    cnt = args[n - 1];
    if (n < 2 * cnt + 1 || k >= cnt) return 0;
    *out = args[n - 2 * k - 3];
    return 1;
}

/* id 0 in ops 257/258/338 is the spouse: GameFlags_ReadField(GF_REG_WIFE_ID 0xC6, 5 bits), as the handlers
 * read it (NpcAi_AllNpcsEligibleForFlavorComment, Script_VMOp_GetNpcScheduleMatchAndId); 0 = not married */
typedef char (__fastcall *ReadFieldFn)(int *out, char sel, int bit, int width);
static uint32_t spouse_id(void)
{
    int v = 0;
    if (!s_okSpouse || (gsf() & GSF_NOT_GAME)) return 0;
    if (!((ReadFieldFn)RF4(NPC_RVA_GameFlags_ReadField))(&v, 0, NPC_GF_REG_WIFE_ID, 5)) return 0;
    return (uint32_t)v;
}

/* ---------------------------------------------------------------- "where is X" script checks (NK_ROOMS)
 * GetActorMapId (op 226, Script_VMOp_QueryNpcScheduleId +0x1FD930: rooms below 0x40 rounded down to a
 * multiple of 4), IsActorInMap (227/228, ScriptVM_Op_QueryNpcCurrentScheduleIsOneOf +0x1FD9F0: compared
 * against a list; id 22 = the child), op 338's vm +68 and GetNpcCurrentMap (339,
 * Script_VMOp_GetNpcCurrentScheduleId +0x203C70: the season added below 0x40 except in winter) all read
 * Npc_GetCurrentScheduleId (+0x227230): record +64 actor's room +0x54 (>= 872: the player's room), else
 * record room +188. A villager hidden here (MODE_HIDE) has an actor here, so they answered "this map"
 * although the players here do not see it. Each PC sends its own view (NK_ROOMS: the getter's value per
 * villager, which ones it shows on its map and which are in its party); the host relays the guests'. For a
 * villager hidden here the answer is taken, in this order, from: a PC that has it in its party (it is with
 * that player), a PC that shows it on its map (the players there see it), the schedule view of this map's
 * authority (whose absence this PC mirrors), the host's schedule view (the world's). Each PC's schedule
 * runs from the shared clock, so these mostly agree; the first two are what some player actually sees.
 * Applied by writing that room into the hidden villager's actor +0x54 around the original handler and
 * putting the old value back right after (rooms_swap / rooms_unswap, game thread), so the game's own code
 * does the rounding, the season, the child and spouse ids and the list compare. Only with a table not
 * older than ROOMS_STALE, only while no scene of this PC's own runs (mp_local_scene(0); a scene here shows
 * every villager, PASS, so none is hidden), only the getter's actor branch (byte-checked); otherwise the
 * answer is the game's own. */
#define NPC_RVA_Npc_GetCurrentScheduleId          0x227230
#define A_ROOM         0x054      /* u32 the actor's room (Npc_GetCurrentScheduleId: >= 872 means the player's room) */
#define ROOMS_EVERY    60         /* ticks between NK_ROOMS sends */
#define ROOMS_GAP      20         /* on change, at most this often */
#define ROOMS_STALE    180        /* a table not refreshed this long is not used */
/* Npc_GetCurrentScheduleId +0x22724E: mov rax,[rcx+40h]; test rax,rax; jz; mov eax,[rax+54h]; cmp eax,368h; jl */
static const uint8_t s_sigSchedId[18] = { 0x48,0x8B,0x41,0x40,0x48,0x85,0xC0,0x74,0x50,0x8B,0x40,0x54,0x3D,0x68,0x03,0x00,0x00,0x7C };
static const struct { uint16_t op; uint32_t rva; } k_mapOps[] = {
    { 226, 0x1FD930 },                      /* GetActorMapId (Script_VMOp_QueryNpcScheduleId) */
    { 227, 0x1FD9F0 }, { 228, 0x1FD9F0 },   /* IsActorInMap (ScriptVM_Op_QueryNpcCurrentScheduleIsOneOf) */
    { 339, 0x203C70 },                      /* GetNpcCurrentMap (Script_VMOp_GetNpcCurrentScheduleId) */
};
static struct { NpcRooms r; uint32_t rx; uint8_t valid; } s_rooms[4];   /* per player: its newest table */
static NpcRooms  s_roomsMine;
static uint32_t  s_roomsSentAt;
static uint16_t  s_roomsSeq;
static int       s_okRooms;           /* the getter reads actor +0x54 as expected: answers may be swapped */
static uint32_t  s_roomsLogAt;
static uint64_t my_party_mask(void);

static int rooms_fresh(int p)
{
    return p >= 0 && p < 4 && p != me() && s_rooms[p].valid && s_tick - s_rooms[p].rx < ROOMS_STALE;
}

/* this PC's view of every villager (what Npc_GetCurrentScheduleId answers here), minus the ones the sync hides */
static void rooms_build(NpcRooms *o)
{
    uint8_t **pa = party();
    int c, k;
    memset(o, 0, sizeof *o);
    o->who = (uint8_t)me();
    for (c = 0; c < NPC_CHARS; c++) o->room[c] = NPC_ROOM_UNKNOWN;
    for (k = 1; k <= 2; k++) {   /* party: the companion actor is where this player is */
        uint8_t *a = pa[k];
        uint32_t ch, v;
        if (!a || task_killed(a) || !(AT(uint32_t, a, A_STATUS) & SF_PARTY)) continue;
        ch = AT(uint32_t, a, A_CHAR);
        v = AT(uint32_t, a, A_ROOM);
        if (ch == 0 || ch >= NPC_CHARS || v >= 872) continue;
        o->party |= 1ull << ch;
        o->room[ch] = (uint16_t)v;
    }
    for (c = 1; c < NPC_CHARS; c++) {
        uint8_t *r = record(c), *a;
        uint32_t v;
        Hook *h;
        if (!r || (o->party & (1ull << c))) continue;
        a = AT(uint8_t *, r, R_ACTOR);
        if (a) {
            uint8_t *node = AT(uint8_t *, a, A_NODE);
            if (task_killed(a)) continue;   /* being removed */
            h = hook_of(a);
            if (h && !h->orphan && h->mode == MODE_HIDE) continue;   /* hidden by the sync here: this view is the one to correct */
            v = AT(uint32_t, a, A_ROOM);
            if (v >= 872) continue;
            if (town_actor(c) == a && !remote_party(c) && !(AT(uint32_t, a, A_CONTROL) & 4) && !(node && (AT(uint32_t, node, N_FLAGS) & 1)))
                o->shown |= 1ull << c;
        } else {
            v = AT(uint16_t, r, R_ROOM);
        }
        o->room[c] = (uint16_t)v;
    }
}

static void rooms_send(const NpcRooms *body)
{
    uint8_t buf[sizeof(NpcMsgHdr) + sizeof(NpcRooms)];
    fill_hdr((NpcMsgHdr *)buf, NK_ROOMS, NPC_NOBODY, 0);
    memcpy(buf + sizeof(NpcMsgHdr), body, sizeof *body);
    mp_npc_send_all(buf, sizeof buf);   /* guest: to the host; host: to every synced guest */
}

static void rooms_tick(int session)
{
    NpcRooms now;
    if (!session) { memset(s_rooms, 0, sizeof s_rooms); return; }
    if (!field_ok() || s_tick % 10 != 0) return;
    rooms_build(&now);
    now.seq = s_roomsSeq;
    if (s_tick - s_roomsSentAt >= ROOMS_EVERY || (memcmp(&now, &s_roomsMine, sizeof now) && s_tick - s_roomsSentAt >= ROOMS_GAP)) {
        now.seq = ++s_roomsSeq;
        s_roomsMine = now;   /* compared with the next build, which carries this seq */
        rooms_send(&now);
        s_roomsSentAt = s_tick;
    }
}

static void on_rooms(int from, const uint8_t *msg, int len)
{
    const NpcRooms *b = (const NpcRooms *)(msg + sizeof(NpcMsgHdr));
    int who;
    if (len < (int)(sizeof(NpcMsgHdr) + sizeof *b)) return;
    who = b->who;
    if (who >= 4 || who == me()) return;
    if (me() == 0 ? (from != who || from == 0) : from != 0) return;   /* a guest's own to the host; the host's (own or relayed) to a guest */
    if (s_rooms[who].valid && s_tick - s_rooms[who].rx < ROOMS_STALE && (int16_t)(b->seq - s_rooms[who].r.seq) <= 0) return;   /* older */
    s_rooms[who].r = *b;
    s_rooms[who].rx = s_tick;
    s_rooms[who].valid = 1;
    if (me() == 0) rooms_send(b);   /* relay to every guest (the sender ignores its own) */
}

/* villager c's room from another PC's view (see above), -1 = not known; *src = whose view */
static int remote_room(int c, int *src)
{
    int p, pass, m = me();
    uint64_t bit = 1ull << c;
    for (pass = 0; pass < 2; pass++)
        for (p = 0; p < 4; p++)
            if (rooms_fresh(p) && ((pass ? s_rooms[p].r.shown : s_rooms[p].r.party) & bit) && s_rooms[p].r.room[c] != NPC_ROOM_UNKNOWN) { *src = p; return s_rooms[p].r.room[c]; }
    if (s_role == 2 && rooms_fresh(s_src) && s_rooms[s_src].r.room[c] != NPC_ROOM_UNKNOWN) { *src = s_src; return s_rooms[s_src].r.room[c]; }
    if (m != 0 && rooms_fresh(0) && s_rooms[0].r.room[c] != NPC_ROOM_UNKNOWN) { *src = 0; return s_rooms[0].r.room[c]; }
    return -1;
}

typedef struct { uint8_t *a; uint32_t was; uint16_t c, room; int8_t src; } RoomSwap;

/* every villager hidden here with a known remote room: actor +0x54 = that room, until rooms_unswap */
static int rooms_swap(RoomSwap *sw)
{
    int c, n = 0;
    if (!s_okRooms || !mp_others_present() || mp_local_scene(0)) return 0;
    __try {
        for (c = 1; c < NPC_CHARS; c++) {
            int v, src = -1;
            uint8_t *a;
            if (!npcs_villager_hidden((uint16_t)c) || (v = remote_room(c, &src)) < 0) continue;
            a = AT(uint8_t *, record(c), R_ACTOR);
            sw[n].a = a;
            sw[n].was = AT(uint32_t, a, A_ROOM);
            sw[n].c = (uint16_t)c;
            sw[n].room = (uint16_t)v;
            sw[n].src = (int8_t)src;
            n++;
            AT(uint32_t, a, A_ROOM) = (uint32_t)v;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        while (n-- > 0) AT(uint32_t, sw[n].a, A_ROOM) = sw[n].was;
        n = 0;
    }
    return n;
}

static void rooms_unswap(const RoomSwap *sw, int n, uint16_t op, const uint8_t *vm)
{
    uint32_t c = 0;
    int i;
    for (i = n - 1; i >= 0; i--) AT(uint32_t, sw[i].a, A_ROOM) = sw[i].was;
    if (!n || s_tick - s_roomsLogAt < 60) return;
    __try { if (!op_arg(vm, 0, &c)) c = 0; if (c == 0 && op == 338) c = spouse_id(); } __except (EXCEPTION_EXECUTE_HANDLER) { c = 0; }
    for (i = 0; i < n; i++)
        if (sw[i].c == c) {
            s_roomsLogAt = s_tick;
            mp_log("npcs: script op %u: villager %u is hidden here (room %u); answered with room %u from player %d's view",
                   op, c, room_id(), sw[i].room, sw[i].src + 1);
            break;
        }
}

static OpFn s_mapOrig[sizeof k_mapOps / sizeof k_mapOps[0]];
static char map_call(int i, void *ctx, uint8_t *vm)
{
    RoomSwap sw[NPC_CHARS];
    int n = rooms_swap(sw);
    char r;
    __try { r = s_mapOrig[i](ctx, vm); }
    __finally { rooms_unswap(sw, n, k_mapOps[i].op, vm); }
    return r;
}
static char __fastcall map_226(void *c, uint8_t *v) { return map_call(0, c, v); }
static char __fastcall map_227(void *c, uint8_t *v) { return map_call(1, c, v); }
static char __fastcall map_228(void *c, uint8_t *v) { return map_call(2, c, v); }
static char __fastcall map_339(void *c, uint8_t *v) { return map_call(3, c, v); }

static char here_call(int i, void *ctx, uint8_t *vm, uint32_t first)
{
    RoomSwap sw[NPC_CHARS];
    int n = k_hereOps[i].op == 338 ? rooms_swap(sw) : 0;   /* 338's vm +68 (its map) and its compare with the player's room */
    char r;
    uint32_t k, c;
    int spouse0 = k_hereOps[i].op == 257 || k_hereOps[i].op == 258 || k_hereOps[i].op == 338;   /* 240/241/282: id 0 = no villager */
    __try { r = s_hereOrig[i](ctx, vm); }
    __finally { rooms_unswap(sw, n, k_hereOps[i].op, vm); }
    if (!s_okHere || !vm || AT(uint32_t, vm, 64) != 1 || !mp_others_present() || mp_local_scene(0)) return r;
    __try {
        for (k = first; op_arg(vm, k, &c); k++) {
            if (c == 0 && spouse0) c = spouse_id();
            if (c == 0 || c >= NPC_CHARS || !npcs_villager_hidden((uint16_t)c)) continue;
            AT(uint32_t, vm, 64) = 0;
            if (s_tick - s_hereLogAt >= 60) {
                s_hereLogAt = s_tick;
                mp_log("npcs: script op %u: villager %u is hidden here; answered \"not here\"", k_hereOps[i].op, c);
            }
            break;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return r;
}
static char __fastcall here_240(void *c, uint8_t *v) { return here_call(0, c, v, 1); }
static char __fastcall here_241(void *c, uint8_t *v) { return here_call(1, c, v, 1); }
static char __fastcall here_257(void *c, uint8_t *v) { return here_call(2, c, v, 0); }
static char __fastcall here_258(void *c, uint8_t *v) { return here_call(3, c, v, 0); }
static char __fastcall here_282(void *c, uint8_t *v) { return here_call(4, c, v, 0); }
static char __fastcall here_338(void *c, uint8_t *v) { return here_call(5, c, v, 0); }

/* every site is byte-checked (hook_call: the call's target; patch_bytes: the table slot's handler) */
static void chat_install(void)
{
    static const struct { uint32_t site, target; void *fn; } calls[] = {
        { NPC_SITE_Greet,    NPC_RVA_NpcAi_TickProximityGreeting,     (void *)greet_hook },
        { NPC_SITE_Chat,     NPC_RVA_Npc_TickSocialChatWithNearbyNpc, (void *)chat_hook },
        { NPC_SITE_NpcGreet, NPC_RVA_NpcAi_TickNpcToNpcGreeting,      (void *)npc_greet_hook },
        { NPC_SITE_Scan,     NPC_RVA_NpcAi_ScanForNearbyVillager,     (void *)scan_hook },
    };
    static void *const hereFn[] = { (void *)here_240, (void *)here_241, (void *)here_257, (void *)here_258, (void *)here_282, (void *)here_338 };
    static const uint8_t sigSfx[10]   = { 0x48,0x89,0x5C,0x24,0x10,0x48,0x89,0x6C,0x24,0x18 };
    static const uint8_t sigEmote[10] = { 0x48,0x89,0x5C,0x24,0x10,0x57,0x48,0x81,0xEC,0xB0 };
    int i, ok = 0, nc = (int)(sizeof calls / sizeof calls[0]);
    for (i = 0; i < nc; i++) ok += hook_call(calls[i].site, calls[i].target, calls[i].fn);
    s_okChat = ok == nc;
    if (ok != nc) mp_log("npcs: greeting/chat hooks %d/%d; villagers' greetings and chats may run on every PC", ok, nc);
    /* without the gesture hook a mirror's own greeting stays off (greet_hook returns, as before 2026-10-21) */
    s_okGreetLocal = s_okChat && hook_call(NPC_SITE_GreetAct, NPC_RVA_Npc_PlayActionId, (void *)greet_act);
    if (s_okChat && !s_okGreetLocal) mp_log("npcs: greeting gesture hook failed; a mirror's player is not greeted by followed villagers");
    if (memcmp(RF4(NPC_RVA_Sfx_PlayAtWorldPos), sigSfx, sizeof sigSfx) || memcmp(RF4(NPC_RVA_Actor_ShowEmote), sigEmote, sizeof sigEmote)) {
        mp_log("npcs: Sfx_PlayAtWorldPos / Actor_ShowEmote have unexpected bytes; the authority's greetings and chats are not sent");
    } else {
        int n = 0;
        for (i = 0; i < (int)(sizeof k_sfxSites / sizeof k_sfxSites[0]); i++) n += hook_call(k_sfxSites[i], NPC_RVA_Sfx_PlayAtWorldPos, (void *)cap_sfx);
        for (i = 0; i < (int)(sizeof k_emoteSites / sizeof k_emoteSites[0]); i++) n += hook_call(k_emoteSites[i], NPC_RVA_Actor_ShowEmote, (void *)cap_emote);
        s_okCap = n > 0;
        if (n != (int)(sizeof k_sfxSites / sizeof k_sfxSites[0] + sizeof k_emoteSites / sizeof k_emoteSites[0]))
            mp_log("npcs: greeting/chat capture hooks %d/%d", n, (int)(sizeof k_sfxSites / sizeof k_sfxSites[0] + sizeof k_emoteSites / sizeof k_emoteSites[0]));
    }
    for (i = 0, ok = 0; i < (int)(sizeof k_hereOps / sizeof k_hereOps[0]); i++) {
        uint64_t expect = (uint64_t)(uintptr_t)RF4(k_hereOps[i].rva), with = (uint64_t)(uintptr_t)hereFn[i];
        char what[48];
        s_hereOrig[i] = (OpFn)RF4(k_hereOps[i].rva);
        wsprintfA(what, "script op %u handler", k_hereOps[i].op);
        if (patch_bytes(NPC_RVA_SceneActionTable + 8u * k_hereOps[i].op, (const uint8_t *)&expect, (const uint8_t *)&with, 8, what)) ok++;
    }
    s_okHere = ok > 0;
    if (ok != (int)(sizeof k_hereOps / sizeof k_hereOps[0])) mp_log("npcs: \"is X here\" op hooks %d/%d", ok, (int)(sizeof k_hereOps / sizeof k_hereOps[0]));
    s_okSpouse = !memcmp(RF4(NPC_RVA_GameFlags_ReadField), s_sigReadField, sizeof s_sigReadField);
    /* "where is X": the answers for villagers hidden here come from the other PCs' NK_ROOMS (rooms_swap) */
    s_okRooms = !memcmp(RF4(NPC_RVA_Npc_GetCurrentScheduleId + 0x1E), s_sigSchedId, sizeof s_sigSchedId);
    if (!s_okRooms) mp_log("npcs: Npc_GetCurrentScheduleId at +%X has unexpected bytes; \"where is X\" answers stay this PC's own", NPC_RVA_Npc_GetCurrentScheduleId);
    else {
        static void *const mapFn[] = { (void *)map_226, (void *)map_227, (void *)map_228, (void *)map_339 };
        for (i = 0, ok = 0; i < (int)(sizeof k_mapOps / sizeof k_mapOps[0]); i++) {
            uint64_t expect = (uint64_t)(uintptr_t)RF4(k_mapOps[i].rva), with = (uint64_t)(uintptr_t)mapFn[i];
            char what[48];
            s_mapOrig[i] = (OpFn)RF4(k_mapOps[i].rva);
            wsprintfA(what, "script op %u handler", k_mapOps[i].op);
            if (patch_bytes(NPC_RVA_SceneActionTable + 8u * k_mapOps[i].op, (const uint8_t *)&expect, (const uint8_t *)&with, 8, what)) ok++;
        }
        mp_log("npcs: \"where is X\" answers for villagers hidden here: ops 226-228/339 %d of 4 wrapped, op 338 %s", ok, s_okHere ? "wrapped" : "not wrapped");
    }
    mp_log("npcs: greetings/chats %s, sent %s, mirror player's own greeting %s, \"is X here\" checks %s (spouse id 0 %s)",
           s_okChat ? "local off on mirrors" : "unchanged", s_okCap ? "on" : "off", s_okGreetLocal ? "on" : "off",
           s_okHere ? "on" : "off", s_okSpouse ? "resolved" : "not looked at");
}

/* ---------------------------------------------------------------- authority: capture and send */

static void capture(int c, uint8_t *a, NpcState *o, int busyWith)
{
    uint8_t *model = AT(uint8_t *, a, A_MODEL), *node = AT(uint8_t *, a, A_NODE);
    memset(o, 0, sizeof *o);
    o->char_id = (uint8_t)c;
    o->busy_with = NPC_NOBODY;
    o->x = AT(int32_t, a, A_X);
    o->y = AT(int32_t, a, A_Y);
    o->z = AT(int32_t, a, A_Z);
    o->depth = AT(int32_t, a, A_DEPTH);
    o->facing = AT(uint16_t, a, A_FACING);
    o->model_yaw = AT(uint16_t, a, A_MODEL_YAW);
    o->anim = (uint16_t)AT(uint32_t, a, A_ANIM_ID);
    o->action_state = (uint16_t)AT(uint32_t, a, A_ACTION_STATE);
    if (model) {
        float r = AT(float, model, M_RATE) * 256.0f;
        o->anim_time = AT(float, model, M_TIME);
        o->rate_q8 = (int16_t)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
    }
    if (node && (AT(uint32_t, node, N_FLAGS) & N_LOOP)) o->flags |= NSF_LOOP;
    if ((node && (AT(uint32_t, node, N_FLAGS) & 1)) || (AT(uint32_t, a, A_CONTROL) & 4)) o->flags |= NSF_HIDDEN;
    if (busyWith >= 0) { o->flags |= NSF_BUSY; o->busy_with = (uint8_t)busyWith; }
    if (emote_up(a)) o->flags |= NSF_EMOTE;
    o->scale = (uint16_t)AT(int32_t, a, A_SCALE);
    o->model_res = (uint16_t)AT(uint32_t, a, A_MODEL_RES);
    o->outfit = (uint8_t)((AT(uint16_t, a, A_OUTFIT) < 0xFF ? AT(uint16_t, a, A_OUTFIT) : 0xFE) + 1);
    o->held_item = held_id(a);
}

static int changed(const NpcState *a, const NpcState *b)
{
    int16_t df = (int16_t)(a->facing - b->facing);
    return abs(a->x - b->x) > 256 || abs(a->y - b->y) > 256 || abs(a->z - b->z) > 1024 || df > 0x80 || df < -0x80
        || a->anim != b->anim || a->action_state != b->action_state || a->flags != b->flags || a->busy_with != b->busy_with
        || a->rate_q8 != b->rate_q8 || a->model_res != b->model_res || a->outfit != b->outfit || a->held_item != b->held_item;
}

/* authority: why villager c is not in the roster (diagnostics for villagers that vanish elsewhere) */
static const char *roster_why(int c)
{
    uint8_t *r = record(c), *a = r ? AT(uint8_t *, r, R_ACTOR) : NULL;
    if (!r) return "no record";
    if (!a) return "no actor on this map";
    if (task_killed(a)) return "its actor is being removed";
    if (in_my_party(a) || (AT(uint32_t, a, A_STATUS) & SF_PARTY)) return "in a party here";
    if (AT(uint32_t, a, A_CONTROL) & 0x40000000u) return "its actor is on another room (control 0x40000000)";
    if ((uint32_t)AT(uint32_t, a, A_CHAR) != (uint32_t)c) return "the record's actor is another character";
    if (remote_party(c)) return "in another player's party";
    return "hidden here";
}

static void auth_send(void)
{
    uint8_t buf[NPC_MSG_MAX];
    NpcMsgHdr *h = (NpcMsgHdr *)buf;
    NpcStatesHead *hd = (NpcStatesHead *)(buf + sizeof *h);
    NpcState *st = (NpcState *)(buf + sizeof *h + sizeof *hd);
    int c, n = 0, full = s_tick - s_lastFull >= NPC_FULL_EVERY;
    uint64_t roster = 0;
    for (c = 1; c < NPC_CHARS; c++) {
        uint8_t *a = town_actor(c);
        Hook *hk;
        NpcState s;
        int busyWith = -1;
        if (!a || remote_party(c) || ((hk = hook_of(a)) != NULL && hk->mode == MODE_HIDE)) {
            s_chr[c].lastValid = 0;
            if (s_chr[c].inRoster && s_tick - s_chr[c].outLogAt >= 60) {
                s_chr[c].outLogAt = s_tick;
                mp_log("npcs: villager %d left the roster sent to the others: %s (record room %u, this room %u)", c, roster_why(c),
                       record(c) ? AT(uint16_t, record(c), R_ROOM) : 0, room_id());
            }
            s_chr[c].inRoster = 0;
            continue;
        }
        s_chr[c].inRoster = 1;
        roster |= 1ull << c;
        if (s_cl[c].claimed) busyWith = me();                                    /* in this PC's scene */
        else if (s_chr[c].castMode == CAST_FOLLOW) busyWith = s_cOwner[c];      /* in its owner's scene */
        else if (s_chr[c].heldBy >= 0) busyWith = s_chr[c].heldBy;
        else if (s_busyChar == c) busyWith = me();
        capture(c, a, &s, busyWith);
        if (!full && s_chr[c].lastValid && !changed(&s, &s_chr[c].last)) continue;
        if (n < NPC_MAX_STATES) { st[n++] = s; s_chr[c].last = s; s_chr[c].lastValid = 1; }
    }
    if (full) s_lastFull = s_tick;
    fill_hdr(h, NK_STATES, NPC_NOBODY, (uint8_t)n);
    memset(hd, 0, sizeof *hd);
    hd->tick = s_tick;
    hd->roster = roster;
    hd->full = (uint8_t)full;
    hd->events = (uint8_t)auth_events((NpcEvent *)(st + n));
    send_room(0, buf, (int)(sizeof *h + sizeof *hd) + n * (int)sizeof(NpcState) + hd->events * (int)sizeof(NpcEvent));
}

/* ---------------------------------------------------------------- local talk */

static int talk_char_now(void)
{
    uint8_t *ctx = (uint8_t *)RF4(NPC_RVA_g_currentSceneContext);
    uint8_t *vm = AT(uint8_t *, ctx, CTX_VM), *a = AT(uint8_t *, ctx, CTX_INTERACT);
    int running = vm && AT(uint32_t, vm, VM_STATE) != 1;
    uint32_t c;
    if (!a || task_killed(a)) return 0;
    c = AT(uint32_t, a, A_CHAR);
    if (c == 0 || c >= NPC_CHARS) return 0;
    if (running) { s_menuFromTalk = 0; return (int)c; }
    /* a screen opened from the talk (shop, request board): GSF 0x800 rose while the talk ran */
    if ((gsf() & GSF_MENU_) && (s_menuFromTalk || s_busyChar == c)) { s_menuFromTalk = 1; return (int)c; }
    s_menuFromTalk = 0;
    return 0;
}

static void send_busy(int c, int on, int to)
{
    uint8_t buf[sizeof(NpcMsgHdr) + sizeof(NpcBusy)];
    NpcBusy *b = (NpcBusy *)(buf + sizeof(NpcMsgHdr));
    fill_hdr((NpcMsgHdr *)buf, NK_BUSY, to, 1);
    memset(b, 0, sizeof *b);
    b->char_id = (uint8_t)c;
    b->on = (uint8_t)on;
    b->seq = ++s_busySeq;
    send_room(1, buf, sizeof buf);
}

static void busy_tick(int role, int streamFrom)
{
    int c = field_ok() ? talk_char_now() : 0;
    int want;
    if (c) { s_busyChar = (uint8_t)c; s_busyEnd = 0; }
    else if (s_busyChar) {
        if (!s_busyEnd) s_busyEnd = s_tick ? s_tick : 1;
        if (s_tick - s_busyEnd >= BUSY_LINGER) { s_busyChar = 0; s_busyEnd = 0; }
    }
    want = (role == 2 && streamFrom >= 0) ? s_busyChar : 0;
    if (s_busySentChar && (s_busySentChar != want || s_busySentTo != streamFrom)) {
        if (s_busySentTo >= 0) send_busy(s_busySentChar, 0, s_busySentTo);
        s_busySentChar = 0;
        s_busySentTo = -1;
    }
    if (want && (s_busySentChar != want || s_tick - s_busySentAt >= BUSY_RESEND)) {
        if (!s_busySentChar) mp_log("npcs: talking with villager %d; asking player %d to hold it", want, streamFrom + 1);
        send_busy(want, 1, streamFrom);
        s_busySentChar = (uint8_t)want;
        s_busySentTo = streamFrom;
        s_busySentAt = s_tick;
    }
}

static void on_busy(int from, const uint8_t *msg, int len)
{
    const NpcMsgHdr *h = (const NpcMsgHdr *)msg;
    const NpcBusy *b = (const NpcBusy *)(msg + sizeof *h);
    if (len < (int)(sizeof *h + sizeof *b) || h->to != me() || b->char_id == 0 || b->char_id >= NPC_CHARS) return;
    if (npc_role(NULL) != 1) return;
    if (b->on) {
        if (s_chr[b->char_id].heldBy != from) mp_log("npcs: player %d talks with villager %u", from + 1, b->char_id);
        s_chr[b->char_id].heldBy = (int8_t)from;
        s_chr[b->char_id].heldRx = s_tick;
    } else if (s_chr[b->char_id].heldBy == from) {
        s_chr[b->char_id].heldBy = -1;
    }
}

/* ---------------------------------------------------------------- parties (host arbitration) */

static void host_party_update(int p, uint64_t mask, uint16_t seq)
{
    uint64_t old;
    int c, q;
    if (p < 0 || p >= 4) return;
    old = s_pmask[p];
    s_pmask[p] = mask;
    s_pseq[p] = seq;
    for (c = 1; c < NPC_CHARS; c++) {
        uint64_t bit = 1ull << c;
        if ((mask & bit) && s_owner[c] == NPC_NOBODY) {
            s_owner[c] = (uint8_t)p;
            mp_log("npcs: villager %d is in player %d's party", c, p + 1);
        }
        if ((old & bit) && !(mask & bit) && s_owner[c] == p) {
            s_owner[c] = NPC_NOBODY;
            for (q = 0; q < 4; q++) if (q != p && (s_pmask[q] & bit)) { s_owner[c] = (uint8_t)q; break; }
            mp_log("npcs: villager %d left player %d's party%s", c, p + 1, s_owner[c] != NPC_NOBODY ? " (another player has it)" : "");
        }
    }
    s_ack[p] = seq;
    s_ownersDirty = 1;
}

static void send_owners(void)
{
    uint8_t buf[sizeof(NpcMsgHdr) + sizeof(NpcOwners)];
    NpcOwners *o = (NpcOwners *)(buf + sizeof(NpcMsgHdr));
    fill_hdr((NpcMsgHdr *)buf, NK_OWNERS, NPC_NOBODY, 0);
    memcpy(o->owner, s_owner, sizeof o->owner);
    memcpy(o->ack, s_ack, sizeof o->ack);
    mp_npc_send_all(buf, sizeof buf);
    s_ownersSentAt = s_tick;
    s_ownersDirty = 0;
}

static void on_party(int from, const uint8_t *msg, int len)
{
    const NpcParty *p = (const NpcParty *)(msg + sizeof(NpcMsgHdr));
    if (len < (int)(sizeof(NpcMsgHdr) + sizeof *p) || me() != 0 || from <= 0 || from >= 4) return;
    host_party_update(from, p->mask & ~1ull, p->seq);
}

static void on_owners(int from, const uint8_t *msg, int len)
{
    const NpcOwners *o = (const NpcOwners *)(msg + sizeof(NpcMsgHdr));
    if (len < (int)(sizeof(NpcMsgHdr) + sizeof *o) || from != 0 || me() == 0) return;
    memcpy(s_owner, o->owner, sizeof s_owner);
    memcpy(s_ack, o->ack, sizeof s_ack);
    s_owner[0] = NPC_NOBODY;
    s_ownersValid = 1;
}

static uint64_t my_party_mask(void)
{
    uint8_t **pa = party();
    uint64_t m = 0;
    int k;
    for (k = 1; k <= 2; k++) {
        uint8_t *a = pa[k];
        uint32_t c;
        if (!a || task_killed(a) || !(AT(uint32_t, a, A_STATUS) & SF_PARTY)) continue;
        c = AT(uint32_t, a, A_CHAR);
        if (c > 0 && c < NPC_CHARS) m |= 1ull << c;
    }
    return m;
}

/* this PC recruited a villager the host gave to another player first: send it home the game's way */
static void dismiss_lost(void)
{
    uint8_t **pa = party(), *ctx = (uint8_t *)RF4(NPC_RVA_g_currentSceneContext), *vm = AT(uint8_t *, ctx, CTX_VM);
    int k, m = me();
    if (!s_okDismiss || !s_ownersValid || s_tick - s_dismissAt < DISMISS_GAP) return;
    if (!field_ok() || scene_on() || (vm && AT(uint32_t, vm, VM_STATE) != 1) || (gsf() & GSF_MENU_) || pool_paused(AT(uint8_t *, pa[0], A_TASK))) return;
    for (k = 1; k <= 2; k++) {
        uint8_t *a = pa[k], *r;
        uint32_t c;
        if (!a || task_killed(a) || !(AT(uint32_t, a, A_STATUS) & SF_PARTY)) continue;
        c = AT(uint32_t, a, A_CHAR);
        if (c == 0 || c >= NPC_CHARS || s_owner[c] == NPC_NOBODY || s_owner[c] == m) continue;
        if ((uint16_t)(s_ack[m] - s_claimSeq[c]) >= 0x8000) continue;   /* the host has not seen my claim yet */
        r = record((int)c);
        if (r && (AT(uint16_t, r, R_FLAGS20) & 4)) continue;   /* spawn-and-place would kill g_currentTask */
        s_dismissAt = s_tick;
        mp_log("npcs: villager %u is already in player %d's party; leaving mine (Companion_SyncToScene(%d))", c, s_owner[c] + 1, k - 1);
        hud_toastf("This villager is already with Player %d", s_owner[c] + 1);
        ((SyncSceneFn)RF4(NPC_RVA_Companion_SyncToScene))((uint8_t)(k - 1));
        return;   /* one per call; the party arrays changed */
    }
}

static void party_tick(int session)
{
    uint64_t mask = my_party_mask();
    int c, m = me();
    if (mask != s_myParty) {
        s_partySeq++;
        for (c = 1; c < NPC_CHARS; c++) if ((mask & (1ull << c)) && !(s_myParty & (1ull << c))) s_claimSeq[c] = s_partySeq;
        s_myParty = mask;
        s_partySentAt = 0xFFFFFFFFu - PARTY_RESEND;   /* send now */
        if (m == 0) host_party_update(0, mask, s_partySeq);
    }
    if (!session) return;
    if (m != 0) {
        if (s_tick - s_partySentAt >= PARTY_RESEND) {
            uint8_t buf[sizeof(NpcMsgHdr) + sizeof(NpcParty)];
            NpcParty *p = (NpcParty *)(buf + sizeof(NpcMsgHdr));
            fill_hdr((NpcMsgHdr *)buf, NK_PARTY, 0, 0);
            memset(p, 0, sizeof *p);
            p->mask = s_myParty;
            p->seq = s_partySeq;
            mp_npc_send_all(buf, sizeof buf);
            s_partySentAt = s_tick;
        }
    } else {
        s_ownersValid = 1;
        if (s_ownersDirty || s_tick - s_ownersSentAt >= PARTY_RESEND) send_owners();
    }
    if (s_myParty) dismiss_lost();
}

/* ---------------------------------------------------------------- scene cast (DESIGN.md section 10b)
 * A running scene finds its villagers through the record table and drives them through the villager's own
 * schedule task (scene moves are stepped by NpcSchedule_StepTowardMoveTarget +0x22BC10 inside the schedule
 * tick): there is no per-scene cast list. What a scene of this PC's own addresses is seen where every action op
 * passes: the scene host's dispatcher, SceneState_t +0x58 = SceneAction_DispatchTableWithCleanup (+0x1F4AC0,
 * stored by ScriptTask_FirstTimeInit at +0x1EE16D; called by Script_VMStep at +0x23F6A8 as (vm +0x7C opcode,
 * vm, host +0x68)), the same heap host whose flag-read callback +0x28 events.c wraps. cast_dispatch reads the
 * villager argument of every op that places, moves, turns, animates, waits on, holds, schedules, shows or
 * dresses a villager (k_castOps, from the op table: arg 0 is the actor, ids 1..47 villagers; SetSceneCast
 * 230/231 lists its cast from arg 1), with the runtime values the handler gets (op_arg), before the handler
 * runs. Such a villager is this PC's at once (MODE_PASS: the op acts on the local actor, not on a streamed one)
 * and claimed (castrules.h) while the scene or its warp chain runs (ctx +116 0x8000, cleared by
 * NpcAi_FinalizeEventAndPostTick +0x1F61F0 after NpcAi_ResetNpcSceneStateAfterEvent +0x2265D0), while a hold
 * it left lasts (strong: record +48 0x80 LockNpcPose park; weak, written by this PC's ops only: +228 bit 0
 * scripted pin 266/267, +52 0x1000 engaged 223, +212 action delay 302, +48 0x20000000 cast-hidden) and
 * CAST_GRACE ticks after. The host keeps one owner per villager (NK_CLAIM / NK_CLAIMS); the owner streams
 * it to the players on its map even as a mirror (cast_send), they follow that stream (cast_mode). */
#define VM_OPCODE      0x7C
static uint8_t s_castOp[(702 + 7) / 8];
static const uint16_t k_castOps[] = {
    99, 100, 101, 102, 103, 104, 106, 107, 108, 109, 110, 111, 112, 113, 114,      /* place, turn */
    115, 116, 117, 118, 119, 120, 121, 122, 123, 124, 125, 126, 127, 128,           /* walk / move */
    129, 130, 131, 132, 133, 134, 137, 138, 139, 140, 141, 174, 191, 192,            /* waits, anims, effects, camera-to-actor */
    206, 207, 208, 209, 210, 222, 223, 224, 225, 244, 246, 250, 251, 252, 253, 254,  /* held items, hand-overs, park, engage, stream-in, anims */
    263, 264, 266, 267, 270, 271, 284, 286, 287, 289,                                /* idle, pin, release, mount, shake, outfit, baby */
    293, 294, 295, 296, 297, 298, 299, 301, 302, 303, 316, 317, 327, 328, 330, 331, 665
};
typedef char (__fastcall *DispatchFn)(int op, uint8_t *vm, void *ud);

static int cast_op(uint32_t op) { return op < 702 && (s_castOp[op >> 3] >> (op & 7)) & 1; }

static void cast_mark(int c, uint32_t op)
{
    uint64_t bit = 1ull << c;
    uint8_t *a;
    Hook *h;
    if (!(s_runTouched & bit) && !s_cl[c].claimed) mp_log("npcs: villager %d is in this PC's scene (op %u): this PC's game drives it", c, op);
    s_runTouched |= bit;
    s_gateTouched |= bit;
    if (s_chr[c].forced) s_chr[c].touchedSinceForce = 1;
    if (!s_cl[c].claimed) { s_cl[c].claimed = 1; s_cl[c].since = s_tick; }
    s_cl[c].lastUse = s_cl[c].lastHold = s_tick;
    /* the op acts on the local actor right now: a streamed (or hidden, or held) one would be overwritten by
     * this frame's post-tick, before modes_tick runs again */
    a = town_actor(c);
    h = a ? hook_of(a) : NULL;
    if (h && !h->orphan && h->mode != MODE_PASS) { s_modeWhy = ""; set_mode(h, MODE_PASS, -1); }
}

static void cast_note(uint32_t op, uint8_t *vm, int after)
{
    uint32_t c = 0, k;
    uint8_t *r;
    if (!cast_op(op) || !op_arg(vm, 0, &c)) return;
    if (!after) {
        if (op == 230 || op == 231) {   /* SetSceneCast(mode, ids...): the cast */
            for (k = 1; op_arg(vm, k, &c); k++) if (c > 0 && c < NPC_CHARS) cast_mark((int)c, op);
        } else if (c > 0 && c < NPC_CHARS) cast_mark((int)c, op);
        return;
    }
    if (c == 0 || c >= NPC_CHARS || !(r = record((int)c))) return;
    /* holds this PC's ops wrote: the fields are synced (npc_220, npc_daily), so the bit alone does not say whose */
    if (op == 266 || op == 267) { if (r[R_FLAGS228] & 1) s_myPin |= 1ull << c; else s_myPin &= ~(1ull << c); }
    else if (op == 270 || op == 271) s_myPin &= ~(1ull << c);
    else if (op == 223 || op == 224) { if (AT(uint32_t, r, R_FLAGS52) & 0x1000) s_myEngage |= 1ull << c; else s_myEngage &= ~(1ull << c); }
    else if (op == 302 || op == 303) s_myDelay |= 1ull << c;
}

static char __fastcall cast_dispatch(int op, uint8_t *vm, void *ud)
{
    uint8_t *scene = AT(uint8_t *, RF4(NPC_RVA_g_currentSceneContext), CTX_VM);
    char r;
    if (vm && vm == scene) __try { cast_note((uint32_t)op, vm, 0); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    r = ((DispatchFn)RF4(NPC_RVA_SceneAction_Dispatch))(op, vm, ud);
    if (vm && vm == scene) __try { cast_note((uint32_t)op, vm, 1); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return r;
}

/* every world load's ScriptTask_FirstTimeInit puts the original back into the (new) host: wrap it again */
static void cast_hook_tick(void)
{
    uint8_t *vm = AT(uint8_t *, RF4(NPC_RVA_g_currentSceneContext), CTX_VM), *host;
    void **slot;
    if (!s_okDispatch || !vm || !(host = AT(uint8_t *, vm, VM_HOST))) return;
    slot = (void **)(host + HOST_DISPATCH);
    if (*slot == RF4(NPC_RVA_SceneAction_Dispatch)) *slot = (void *)cast_dispatch;
}

/* this PC's claims, one tick (game thread, also without a session: the holds are this PC's own) */
static void cast_local_tick(void)
{
    uint8_t *ctx = (uint8_t *)RF4(NPC_RVA_g_currentSceneContext);
    int c, run = vm_scene_on() || scene_on();
    if (run) s_lastVmAt = s_tick;
    else if ((AT(uint32_t, ctx, CTX_STATE) & 0x8000) && s_tick - s_lastVmAt < CHAIN_CAP) run = 1;   /* a warp chain */
    if (!run) s_runTouched = 0;
    for (c = 1; c < NPC_CHARS; c++) {
        uint8_t *r = record(c);
        uint64_t bit = 1ull << c;
        int strong = 0, weak = 0, was = s_cl[c].claimed;
        if (r) {
            uint32_t f48 = AT(uint32_t, r, R_FLAGS48);
            if ((s_myPin & bit) && !(r[R_FLAGS228] & 1)) s_myPin &= ~bit;
            if ((s_myEngage & bit) && !(AT(uint32_t, r, R_FLAGS52) & 0x1000)) s_myEngage &= ~bit;
            if ((s_myDelay & bit) && !AT(uint16_t, r, R_MOVE_DELAY)) s_myDelay &= ~bit;
            strong = (f48 & R_STORY_LOCK) != 0;
            weak = ((s_myPin | s_myEngage | s_myDelay) & bit) || (f48 & 0x20000000u);
        } else {
            s_myPin &= ~bit; s_myEngage &= ~bit; s_myDelay &= ~bit;
        }
        if (cast_local_step(&s_cl[c], run && (s_runTouched & bit), strong, weak, s_tick, CAST_GRACE, CAST_WEAK_CAP) != was)
            mp_log("npcs: villager %d %s", c, was ? "released by this PC's scene (its holds are gone)"
                                                 : "held by this PC's story (LockNpcPose): this PC's game drives it");
        if (!s_cl[c].claimed) { s_chr[c].claimToast = 0; s_chr[c].touchedSinceForce = 0; }
    }
}

static uint64_t claim_mask(void)
{
    uint64_t m = 0;
    int c;
    for (c = 1; c < NPC_CHARS; c++) if (s_cl[c].claimed) m |= 1ull << c;
    return m;
}

/* villager c's room on this PC (Npc_GetCurrentScheduleId's answer: actor +0x54, the player's room above 871, else record +188) */
static uint16_t villager_room(int c)
{
    uint8_t *r = record(c), *a = r ? AT(uint8_t *, r, R_ACTOR) : NULL;
    uint32_t v;
    if (!r) return NPC_ROOM_UNKNOWN;
    if (a && !task_killed(a)) { v = AT(uint32_t, a, A_ROOM); return (uint16_t)(v >= 872 ? room_id() : v); }
    return AT(uint16_t, r, R_ROOM);
}

static void cast_apply_table(uint64_t active, const uint8_t *owner, const uint16_t *vroom, const uint16_t *proom)
{
    int c;
    for (c = 1; c < NPC_CHARS; c++)
        if (s_cValid && owner[c] != s_cOwner[c])
            mp_log("npcs: villager %d: %s", c, owner[c] == NPC_NOBODY ? "no longer in a player's scene"
                   : owner[c] == me() ? "in this PC's scene (the host agrees)" : "in another player's scene");
    memcpy(s_cOwner, owner, sizeof s_cOwner);
    memcpy(s_cVroom, vroom, sizeof s_cVroom);
    memcpy(s_cProom, proom, sizeof s_cProom);
    s_cActive = active;
    s_cOwner[0] = NPC_NOBODY;
    s_cValid = 1;
}

static void send_claims(void)
{
    uint8_t buf[sizeof(NpcMsgHdr) + sizeof(NpcClaims)];
    NpcClaims *o = (NpcClaims *)(buf + sizeof(NpcMsgHdr));
    int c;
    fill_hdr((NpcMsgHdr *)buf, NK_CLAIMS, NPC_NOBODY, 0);
    memset(o, 0, sizeof *o);
    memcpy(o->owner, s_ch.owner, sizeof o->owner);
    for (c = 1; c < NPC_CHARS; c++) {
        o->vroom[c] = s_ch.owner[c] < 4 ? s_chVroom[s_ch.owner[c]][c] : NPC_ROOM_UNKNOWN;
        if (s_ch.owner[c] < 4 && (s_chActive[s_ch.owner[c]] & (1ull << c))) o->active |= 1ull << c;
    }
    memcpy(o->proom, s_chProom, sizeof o->proom);
    mp_npc_send_all(buf, sizeof buf);
    cast_apply_table(o->active, o->owner, o->vroom, o->proom);
    s_chSentAt = s_tick;
    s_chDirty = 0;
}

static void host_claim(int p, uint64_t mask, uint64_t active, const uint16_t *rooms, uint16_t proom)
{
    int c;
    if (p < 0 || p >= 4) return;
    if ((active & mask) != s_chActive[p]) { s_chActive[p] = active & mask; s_chDirty = 1; }
    for (c = 1; c < NPC_CHARS; c++) {
        uint16_t v = (mask & (1ull << c)) ? rooms[c] : NPC_ROOM_UNKNOWN;
        if (v != s_chVroom[p][c]) { s_chVroom[p][c] = v; s_chDirty = 1; }
    }
    if (proom != s_chProom[p]) { s_chProom[p] = proom; s_chDirty = 1; }
    if (mask != s_ch.mask[p]) s_chDirty = 1;
    if (cast_host_set(&s_ch, p, mask, s_tick)) s_chDirty = 1;
}

/* claims to the host, the host's table to everyone */
static void cast_net_tick(int session)
{
    uint64_t mask, active;
    uint16_t rooms[NPC_CHARS], my = room_id();
    int c, roomsChanged = 0;
    if (!session) {
        if (s_cValid || s_ch.mask[0]) mp_log("npcs: scene cast table cleared (nobody shares the world)");
        cast_host_init(&s_ch);
        memset(s_chVroom, 0xFF, sizeof s_chVroom);
        memset(s_chProom, 0xFF, sizeof s_chProom);
        memset(s_chActive, 0, sizeof s_chActive);
        s_cValid = 0;
        s_cActive = 0;
        memset(s_cOwner, NPC_NOBODY, sizeof s_cOwner);
        s_claimSent = 0;
        return;
    }
    mask = claim_mask();
    active = mask & s_runTouched;
    for (c = 0; c < NPC_CHARS; c++) {
        rooms[c] = (mask & (1ull << c)) ? villager_room(c) : NPC_ROOM_UNKNOWN;
        if (rooms[c] != s_claimRoomSent[c]) roomsChanged = 1;
    }
    if (me() == 0) {
        host_claim(0, mask, active, rooms, my);
        if (cast_host_expire(&s_ch, s_tick, CLAIM_TIMEOUT)) { s_chDirty = 1; mp_log("npcs: a guest's scene claims timed out"); }
        if (s_chDirty || s_tick - s_chSentAt >= CLAIM_RESEND) send_claims();
        return;
    }
    if (mask != s_claimSent || active != s_activeSent || (mask && (roomsChanged || my != s_claimMyRoomSent || s_tick - s_claimSentAt >= CLAIM_RESEND))) {
        uint8_t buf[sizeof(NpcMsgHdr) + sizeof(NpcClaim)];
        NpcClaim *b = (NpcClaim *)(buf + sizeof(NpcMsgHdr));
        fill_hdr((NpcMsgHdr *)buf, NK_CLAIM, 0, 0);
        memset(b, 0, sizeof *b);
        b->mask = mask;
        b->active = active;
        b->seq = ++s_castSeq;
        memcpy(b->room, rooms, sizeof b->room);
        mp_npc_send_all(buf, sizeof buf);
        s_claimSent = mask;
        s_activeSent = active;
        memcpy(s_claimRoomSent, rooms, sizeof s_claimRoomSent);
        s_claimMyRoomSent = my;
        s_claimSentAt = s_tick;
    }
}

/* two scenes want one villager: the host gave it to the first; this PC's scene keeps its own copy (said once) */
static void cast_second_toast(void)
{
    int c;
    if (!s_cValid) return;
    for (c = 1; c < NPC_CHARS; c++) {
        int o = s_cOwner[c];
        if (!s_cl[c].claimed || o == NPC_NOBODY || o == me() || o >= 4 || s_chr[c].claimToast) continue;
        s_chr[c].claimToast = 1;
        mp_log("npcs: villager %d is also in player %d's scene (it had it first); this PC's scene drives its own copy here, the others see player %d's", c, o + 1, o + 1);
        hud_toastf("This villager is in Player %d's event too", o + 1);
    }
}

static void on_claim(int from, const uint8_t *msg, int len)
{
    const NpcMsgHdr *h = (const NpcMsgHdr *)msg;
    const NpcClaim *b = (const NpcClaim *)(msg + sizeof *h);
    if (len < (int)(sizeof *h + sizeof *b) || me() != 0 || from <= 0 || from >= 4) return;
    host_claim(from, b->mask, b->active, b->room, h->room);
}

static void on_claims(int from, const uint8_t *msg, int len)
{
    const NpcClaims *o = (const NpcClaims *)(msg + sizeof(NpcMsgHdr));
    if (len < (int)(sizeof(NpcMsgHdr) + sizeof *o) || from != 0 || me() == 0) return;
    cast_apply_table(o->active, o->owner, o->vroom, o->proom);
}

/* villager c's place in the scene cast here (castrules.h cast_mode) */
static int cast_mode_of(int c, uint16_t room)
{
    int o = s_cValid ? s_cOwner[c] : CAST_NOBODY, here = 0;
    if (o != CAST_NOBODY && o < 4 && o != me()) here = puppet_actor(slot_of_player(o)) != NULL;
    return cast_mode(s_cl[c].claimed, o, me(), here, (o < 4) ? s_cProom[o] : -1, s_cVroom[c], room);
}

/* the owner's stream of the villagers its scenes hold, while it is not the place's authority (whose own
 * NK_STATES carry them) and another player is on this place; 30 Hz, every one every NPC_FULL_EVERY ticks */
static void cast_send(int role)
{
    static uint32_t lastFull;
    uint8_t buf[NPC_MSG_MAX];
    NpcMsgHdr *h = (NpcMsgHdr *)buf;
    NpcStatesHead *hd = (NpcStatesHead *)(buf + sizeof *h);
    NpcState *st = (NpcState *)(buf + sizeof *h + sizeof *hd);
    int c, n = 0, full = s_tick - lastFull >= NPC_FULL_EVERY;
    uint64_t roster = 0;
    if (role == 1 || mp_map_others() <= 0 || s_tick % NPC_SEND_EVERY) return;
    for (c = 1; c < NPC_CHARS; c++) {
        uint8_t *a;
        NpcState s;
        if (!(s_cl[c].claimed || (s_cValid && s_cOwner[c] == me())) || !(a = town_actor(c))) { s_chr[c].clastValid = 0; continue; }
        roster |= 1ull << c;
        capture(c, a, &s, me());
        if (!full && s_chr[c].clastValid && !changed(&s, &s_chr[c].clast)) continue;
        if (n < NPC_MAX_STATES) { st[n++] = s; s_chr[c].clast = s; s_chr[c].clastValid = 1; }
    }
    if (!roster) return;
    if (full) lastFull = s_tick;
    fill_hdr(h, NK_STATES, NPC_NOBODY, (uint8_t)n);
    memset(hd, 0, sizeof *hd);
    hd->tick = s_tick;
    hd->roster = roster;
    hd->full = (uint8_t)full;
    hd->cast = 1;
    send_room(0, buf, (int)(sizeof *h + sizeof *hd) + n * (int)sizeof(NpcState));
}

/* "Player N is in a cutscene", once per scene that lasts a second (map-entry scenes that only set flags run a
 * few frames), for a player on this map (PST_BUSY = its mp_local_scene(0)) */
static void busy_toast_tick(void)
{
    int p;
    for (p = 0; p < 4; p++) {
        int slot, f, busy = 0;
        if (p == me()) continue;
        slot = slot_of_player(p);
        if (slot >= 1 && slot <= PUPPET_MAX_PEERS && (f = puppet_flags(slot)) >= 0)
            busy = (f & PST_BUSY) && puppet_actor(slot) != NULL;
        s_peerBusy[p] = busy ? s_peerBusy[p] + 1 : 0;
        if (s_peerBusy[p] == 60) hud_toastf("Player %d is in a cutscene", p + 1);
    }
}

/* Talking to a villager another player's scene drives here: Player_TickFieldInteraction (+0x166770) calls
 * Npc_OnInteract_QueueEventByStoryGate (+0x1F4170) at three sites (k_talkSites) to start a talk (game event 4);
 * its result is unused and the caller then sets the player's interaction cooldown (+0x743 = 8), as when the
 * game itself queues nothing (a cutscene object up, the queue full). For such a villager the event is not
 * queued: the talk would run this PC's dialogue on a villager the owner's stream walks around, and its hold
 * would reach the owner's scene. Gifts (game event 5, the throw at +0x166CD0) are not refused here. */
typedef char (__fastcall *InteractFn)(uint8_t *actor);
static char __fastcall talk_hook(uint8_t *a)
{
    int o = -1;
    uint32_t c = 0;
    __try {
        if (a && !task_killed(a)) c = AT(uint32_t, a, A_CHAR);
        if (c > 0 && c < NPC_CHARS && town_actor((int)c) == a) o = npcs_scene_owner((uint16_t)c);
    } __except (EXCEPTION_EXECUTE_HANDLER) { o = -1; }
    if (o >= 0) {
        if (s_tick - s_talkToastAt >= 60) {
            s_talkToastAt = s_tick;
            hud_toastf("This villager is busy with Player %d", o + 1);
            mp_log("npcs: talk with villager %u refused: it is in player %d's scene", c, o + 1);
        }
        return 1;
    }
    return ((InteractFn)RF4(NPC_RVA_Npc_OnInteract_QueueEvent))(a);
}

/* ---------------------------------------------------------------- schedule navigation guard
 * NpcSchedule_BeginNavigationToCurrentSlice (+0x22D330) builds a villager's path with Nav_BuildPathFromAToB
 * (+0x231060; packet u16 {start room, x, y, end room, x, y}, script units). That one takes the start and end
 * nodes from Nav_FindNearestNodeInGroup (+0x2316A0), which answers 0 for a room whose node group is empty, and
 * then reads node 0 of that room's group unchecked: a room without nodes faults on a null node
 * (+0x2312BF, reported 2026-10-21 from a guest while the other player ran Volkanon's intro scene by the stump).
 * The call at +0x22D4E3 has the start room checked by the game; the one at +0x22D6FF (a villager walking on
 * from mid-slice, record +48 0x400 with a position) has only the end room checked. Both calls go through
 * nav_guard: a room outside the 161 groups or with an empty group, on either end, means no path is built (the
 * path buffer stays as it was, as when the game's own checks there fail), and a fault inside is caught. The
 * group table: record table +0x1C0 = the nav data, +0x1B0 = the group offset, 4 B per room {u8, u8 count, u16 first}. */
#define NAV_ROOMS 0xA1
static const uint32_t k_navSites[] = { 0x22D4E3, 0x22D6FF };
#define NPC_RVA_Nav_BuildPathFromAToB 0x231060
typedef void *(__fastcall *NavBuildFn)(uint16_t *packet, void *out);
static uint32_t s_navSkips, s_navLogAt;

static int nav_room_ok(uint32_t room)
{
    uint8_t *tbl = RF4V(uint8_t *, NPC_RVA_g_npcRecordTable), *nav;
    if (!tbl || room >= NAV_ROOMS || !(nav = AT(uint8_t *, tbl, 0x1C0))) return 0;
    return nav[AT(uint32_t, tbl, 0x1B0) + 4 * room + 1] != 0;
}

static void *__fastcall nav_guard(uint16_t *pk, void *out)
{
    int ok = 0;
    __try { ok = pk && nav_room_ok(pk[0]) && nav_room_ok(pk[3]); } __except (EXCEPTION_EXECUTE_HANDLER) { ok = 0; }
    if (ok) {
        __try { return ((NavBuildFn)RF4(NPC_RVA_Nav_BuildPathFromAToB))(pk, out); }
        __except (EXCEPTION_EXECUTE_HANDLER) { ok = 0; }
    }
    s_navSkips++;
    if (s_tick - s_navLogAt >= 300) {
        s_navLogAt = s_tick;
        __try {
            mp_log("npcs: villager path from room %u (%d,%d) to room %u (%d,%d) not built: a room without navigation nodes (%u so far)",
                   pk[0], (int16_t)pk[1], (int16_t)pk[2], pk[3], (int16_t)pk[4], (int16_t)pk[5], s_navSkips);
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    return out;
}

/* ---------------------------------------------------------------- villager unlocks (gate_tick)
 * Amber, Dylas, Dolce and Leon join the town at story progress 60 / 99 / 139 / 209, Illuminata's day states
 * open at 60, Doug leaves the hospital with FLG_DAG_IN_HOSPITAL, Ventuswill and the children have their flags:
 * Schedule_ApplyStoryGatesAndFestivalNpcSubstitution (+0x231A50, called by
 * NpcSchedule_PrepareDailyOutfitActionsAndPosition +0x2301A0 when a schedule is planned) gives them state 16
 * (hidden) until then, reading the story from g_storyProgressFlag9bit (+0xE94F70, a per-PC copy of
 * REG_MAIN_SCENARIO that scene ends, map changes and loads refresh). Their plan is made only at a day start
 * (Day_RefreshNpcSchedules +0x226B40), a load (Schedule_RefreshKeyNpcs +0x1F1570 re-plans 13, 8, 17, 20 and
 * the child) or by the unlocking scene's own ops. The scene runs on one PC; the others get the story flag
 * through the sync but nothing re-plans the villager, so it stayed hidden there (and the authority's roster
 * lacked it, hiding it from its mirrors too) until a reload or the next morning (2026-10-21). gate_tick asks
 * the gate for each of these villagers every 15 ticks while no scene of this PC's own runs (with today's state,
 * record +17, and the story copy refreshed from the flags as the game does at every scene end); when the
 * answer changes and no scene of this PC addressed the villager meanwhile (the unlocking scene placed it on
 * its PC), the villager is re-planned the game's way, NpcSchedule_ResetParsePlanAndApplyCalendar (+0x2262C0)
 * with today's state, as Schedule_RefreshKeyNpcs does. Not for a villager in a party here, parked by this PC's
 * story, script-hidden, claimed by a scene, or whose record is being removed (+20 bit 4). */
static const uint8_t k_gated[] = { 8, 13, 14, 15, 17, 20, 21, 22, 23 };
typedef char (__fastcall *GateFn)(uint16_t *id, uint8_t *state);
typedef void (__fastcall *ResetPlanFn)(uint16_t c, uint8_t state);

static int gate_key(int c)
{
    uint8_t *r = record(c), st;
    uint16_t id = (uint16_t)c;
    char hidden;
    if (!r) return 0;
    st = r[R_STATE];
    hidden = ((GateFn)RF4(NPC_RVA_Schedule_ApplyStoryGates))(&id, &st);
    return (hidden || st != r[R_STATE]) ? st + 1 : 0;
}

static void gate_replan(int c, int was, int now)
{
    uint8_t *r = record(c), *a;
    const char *skip = NULL;
    if (!r) return;
    a = AT(uint8_t *, r, R_ACTOR);
    if (AT(uint16_t, r, R_FLAGS20) & 4) skip = "its record is being removed";
    else if ((AT(uint32_t, r, R_FLAGS48) & 4u) || (a && (in_my_party(a) || (AT(uint32_t, a, A_STATUS) & SF_PARTY)))) skip = "in a party here";
    else if (story_held(r) || s_cl[c].claimed) skip = "held by this PC's scene";
    else if (AT(uint32_t, r, R_FLAGS48) & 0x20000000u) skip = "hidden by a script here";
    else if (r[R_STATE] > 17) skip = "no schedule state today";
    if (skip) { mp_log("npcs: villager %d: schedule gate %d -> %d (another PC's story); not re-planned: %s", c, was, now, skip); return; }
    __try { ((ResetPlanFn)RF4(NPC_RVA_NpcSchedule_ResetParsePlan))((uint16_t)c, r[R_STATE]); }
    __except (mp_fault_filter(GetExceptionInformation(), "npcs", "re-planning villagers after another PC's story", "re-planning a villager after its unlock faulted; turned off")) { s_okGate = 0; mp_log("npcs: the fault was in villager %d", c); return; }
    mp_log("npcs: villager %d: schedule gate %d -> %d after another PC's story; re-planned here (state %u, room %u)",
           c, was, now, r[R_STATE], AT(uint16_t, r, R_ROOM));
}

static void gate_tick(int session)
{
    int i, v = 0;
    if (!s_okGate || !session) { s_gateValid = 0; return; }
    if (s_tick % 15 || !field_ok() || mp_local_scene(1) || scene_on() || (gsf() & GSF_MENU_)) return;
    __try {
        if (s_okSpouse && ((ReadFieldFn)RF4(NPC_RVA_GameFlags_ReadField))(&v, 0, 0, 9)   /* REG_MAIN_SCENARIO */
            && RF4V(uint32_t, NPC_RVA_g_storyProgressFlag9bit) != (uint32_t)v) {
            mp_log("npcs: story progress copy %u -> %u (from the shared flags)", RF4V(uint32_t, NPC_RVA_g_storyProgressFlag9bit), v);
            RF4V(uint32_t, NPC_RVA_g_storyProgressFlag9bit) = (uint32_t)v;   /* as every scene end does */
        }
        for (i = 0; i < (int)sizeof k_gated; i++) {
            int c = k_gated[i], k = gate_key(c);
            if (!s_gateValid) { s_gateKey[c] = (uint8_t)k; continue; }
            if (k == s_gateKey[c]) continue;
            if (cast_gate_replan(1, (s_gateTouched >> c) & 1)) gate_replan(c, s_gateKey[c], k);
            else mp_log("npcs: villager %d: schedule gate %d -> %d by this PC's own scene", c, s_gateKey[c], k);
            s_gateKey[c] = (uint8_t)k;
        }
    } __except (mp_fault_filter(GetExceptionInformation(), "npcs", "re-planning villagers after another PC's story", "the villager unlock check faulted; turned off")) { s_okGate = 0; return; }
    s_gateValid = 1;
    s_gateTouched = 0;
}

static void cast_install(void)
{
    int i, ok;
    for (i = 0; i < (int)(sizeof k_castOps / sizeof k_castOps[0]); i++) s_castOp[k_castOps[i] >> 3] |= (uint8_t)(1u << (k_castOps[i] & 7));
    s_okDispatch = !memcmp(RF4(NPC_RVA_SceneAction_Dispatch), s_sigDispatch, sizeof s_sigDispatch);
    if (!s_okDispatch) mp_log("npcs: SceneAction_DispatchTableWithCleanup at +%X has unexpected bytes; scenes' villagers are not claimed", NPC_RVA_SceneAction_Dispatch);
    for (i = 0, ok = 0; i < (int)(sizeof k_talkSites / sizeof k_talkSites[0]); i++) ok += hook_call(k_talkSites[i], NPC_RVA_Npc_OnInteract_QueueEvent, (void *)talk_hook);
    s_okTalkGate = ok;
    for (i = 0, ok = 0; i < (int)(sizeof k_navSites / sizeof k_navSites[0]); i++) ok += hook_call(k_navSites[i], NPC_RVA_Nav_BuildPathFromAToB, (void *)nav_guard);
    s_okNavGuard = ok;
    s_okGate = !memcmp(RF4(NPC_RVA_Schedule_ApplyStoryGates), s_sigGates, sizeof s_sigGates)
            && !memcmp(RF4(NPC_RVA_NpcSchedule_ResetParsePlan), s_sigResetPlan, sizeof s_sigResetPlan) && s_okSpouse;
    cast_host_init(&s_ch);
    memset(s_chVroom, 0xFF, sizeof s_chVroom);
    memset(s_chProom, 0xFF, sizeof s_chProom);
    memset(s_cOwner, NPC_NOBODY, sizeof s_cOwner);
    mp_log("npcs: scene cast %s, talk refusal %d/3 sites, navigation guard %d/2 sites, villager unlocks %s",
           s_okDispatch ? "on" : "off", s_okTalkGate, s_okNavGuard, s_okGate ? "re-planned" : "not watched");
}

/* ---------------------------------------------------------------- per-villager mode */

static void try_spawn(int c, uint16_t room)
{
    Chr *ch = &s_chr[c];
    uint8_t *r = record(c), *t;
    NpcState s;
    float at;
    uint32_t st;
    int br;
    if (!s_spawnOn || !r || AT(uint8_t *, r, R_ACTOR) || remote_party(c) || mp_local_scene(0)) return;
    if (ch->spawnTries >= SPAWN_TRIES || (ch->spawnAt && s_tick - ch->spawnAt < SPAWN_GAP)) return;
    if (AT(uint16_t, r, R_FLAGS20) & 4) return;                     /* being removed */
    if (AT(uint32_t, r, R_FLAGS48) & (4u | 0x20000000u)) return;     /* recruited / hidden by a script here */
    if (AT(uint16_t, r, R_ROOM) == R_ROOM_AWAY) return;             /* not on any map in this PC's schedule */
    t = AT(uint8_t *, r, R_TASK);
    if (!t || AT(uint8_t *, t, T_WORK) != r || (AT(uint32_t, t, T_FLAGS) & TF_KILL)) return;
    if (!sample(c, &s, &at, &st, &br) || (s.flags & NSF_HIDDEN)) return;
    /* The game's own spawn: the schedule task's next tick (NpcSchedule_TickActorSpawnAndPlace) sees
     * record room == this room and spawns the actor at record +192/+196, as a script stream-in does. */
    ch->spawnAt = s_tick;
    ch->spawnTries++;
    if (!ch->forced) {
        ch->forced = 1;
        ch->origRoom = AT(uint16_t, r, R_ROOM);
        ch->origX = AT(int32_t, r, R_X);
        ch->origY = AT(int32_t, r, R_Y);
    }
    ch->forcedRoom = room;
    mp_log("npcs: villager %d is here on player %d's map but not on mine (record room %u); spawning it (try %u)",
           c, (ch->castSrc >= 0 ? ch->castSrc : s_src) + 1, AT(uint16_t, r, R_ROOM), ch->spawnTries);
    AT(int32_t, r, R_X) = s.x;
    AT(int32_t, r, R_Y) = s.y;
    AT(uint16_t, r, R_ROOM) = room;
}

/* Undo try_spawn: this PC's schedule gets its own room and spot back, and a villager actor it
 * spawned for the stream is removed the schedule's own way (NpcSchedule_TickActorSpawnAndPlace
 * destroys an actor with control 0x40000000 whose record room is not this room and goes back to
 * NpcSchedule_AI). Run whenever this PC would drive it: not a mirror any more, the room changed, the
 * authority dropped it, the session ended. Left forced, the local schedule ran another map's route
 * from a spot on this one (villagers walked through walls, stood in odd places, and were streamed
 * that way once this PC became the authority, 2026-10-21). A record the schedule moved meanwhile
 * (its own room change) is its own again and stays. */
static void unforce(int c, const char *why)
{
    Chr *ch = &s_chr[c];
    uint8_t *r = record(c), *a;
    if (!ch->forced) return;
    ch->forced = 0;
    if (!r) return;
    if (story_held(r)) { mp_log("npcs: villager %d is parked here by this PC's story; its record stays as the story left it (%s)", c, why); return; }
    /* a scene of this PC's own addressed it after the spawn: the scene placed it (TeleportActor on this same room
     * passes the room test below) and may still need it; destroyed here, its chain found no actor (2026-10-21) */
    if (ch->touchedSinceForce) { mp_log("npcs: villager %d: this PC's scene used it since it was spawned for the stream; its record stays (%s)", c, why); return; }
    if (AT(uint16_t, r, R_ROOM) != ch->forcedRoom) { mp_log("npcs: villager %d: its schedule moved it meanwhile; left as is", c); return; }
    AT(uint16_t, r, R_ROOM) = ch->origRoom;
    AT(int32_t, r, R_X) = ch->origX;
    AT(int32_t, r, R_Y) = ch->origY;
    a = AT(uint8_t *, r, R_ACTOR);
    if (a && ch->origRoom != room_id()) AT(uint32_t, a, A_CONTROL) |= 0x40000000u;
    mp_log("npcs: villager %d back to this PC's schedule (room %u; %s)", c, ch->origRoom, why);
}

static void unforce_all(const char *why)
{
    int c;
    for (c = 1; c < NPC_CHARS; c++) unforce(c, why);
}

/* the same while this PC goes on mirroring the place: not a villager it follows from a scene owner's stream
 * (spawned for that stream: the owner's scene is not over) */
static void unforce_idle(const char *why)
{
    int c;
    for (c = 1; c < NPC_CHARS; c++) if (s_chr[c].castMode != CAST_FOLLOW) unforce(c, why);
}

/* relations.c (a guest's traveller records made to match the host's daily list, chars 24..47): a record
 * held for a talk here stays; a destroyed one takes nothing of ours along (the new record is the game's) */
int npcs_traveller_busy(int c) { return c > 0 && c < NPC_CHARS && (s_chr[c].heldBy >= 0 || s_cl[c].claimed); }   /* held for a talk, or in this PC's scene / chain */
void npcs_traveller_gone(int c)
{
    Chr *ch;
    if (c <= 0 || c >= NPC_CHARS) return;
    ch = &s_chr[c];
    if (ch->forced) mp_log("npcs: villager %d: its record was remade; the forced spot is dropped", c);
    ch->forced = 0;
    ch->spawnTries = 0;
    ch->spawnAt = 0;
    ch->mmHidden = 0;
}

/* ---------------------------------------------------------------- take-over: re-plan from the streamed spot
 * A followed villager stands where the authority's stream put it, but this PC's schedule state is its own:
 * the slice index (+22/+23), the path buffer (+120, heap: Nav_BuildPathFromAToB), the move command
 * (+72..+91), the "locked in place" spot (+172/+174 with +48 bit 0x2000, which NpcSchedule_TickActorBehavior
 * writes into the actor every tick), all made from this PC's timing and RNG (the route variant +256 at a
 * spawn, the depart jitter +132). When this PC starts to drive it (the authority left the place, the stream
 * stopped, nobody shares the world), that state walked it toward a stale target or put it back on a spot
 * from before: a jump. The schedule state is not streamed instead: it holds heap pointers and per-PC RNG
 * results, and the shared clock already gives both PCs the same time slices.
 * So the game's own re-plan runs once, from where the villager stands: Npc_ApplyScheduleState (+0x226960,
 * as script op ApplyNpcScheduleState / Script_VMOp_ApplyNpcScheduleState +0x20CEF0 and the rain change in
 * NpcSchedule_FinalizeDailyResetAndDispatchNavigation do) with the state it has (record +17). Its third
 * branch, the only one let through here: Npc_StreamInById(c, actor room) (record room = the actor's,
 * +48 bits 0x2000 / 0x80000 off), the move command and +144.. cleared, +48 |= 0x10. The next schedule tick
 * then runs NpcSchedule_RebuildForCurrentTimeSlice (+0x22EC60: slice for the current time, path freed, +48
 * 0x20 depart) and NpcSchedule_BeginNavigationToCurrentSlice (+0x22D330: a path from the actor's position
 * and room), and the villager walks on from its spot. Not let through: record +52 bit 0x1000 (the first
 * branch, an engaged villager), +228 bit 0, or room 40 at y below 0xE8000 with zone-2 flag 73 (the second branch,
 * NpcSchedule_ResetParsePlanAndApplyCalendar with a smoke effect at the villager); word +20 bit 4 (being
 * removed: Npc_StreamInById's NpcSchedule_TickActorSpawnAndPlace would kill g_currentTask), recruited or
 * script-hidden records, a parked schedule tick, an actor on another room, a scene of this PC's own, this
 * player's talk. A villager try_spawn put here for the stream is then this PC's own (record room = here,
 * x/y = its spot, re-planned): it stays instead of being removed by unforce. */
typedef void (__fastcall *ApplyStateFn)(uint16_t c, uint8_t state);

static int fest_branch(const uint8_t *a)   /* Npc_ApplyScheduleState's second-branch test at +0x2269E8 */
{
    uint8_t *gb;
    const uint32_t *bits;
    uint32_t bit;
    if (AT(uint32_t, a, 84) != 40 || AT(int32_t, a, A_Y) >= 0xE8000 || (gsf() & GSF_NOT_GAME)) return 0;
    gb = RF4V(uint8_t *, NPC_RVA_g_gameFlagsBuffer);
    if (!gb || !(bits = AT(const uint32_t *, gb, 8))) return 1;   /* unknown: no re-plan */
    bit = AT(uint32_t, gb, 0) + 0x49;
    return (bits[bit >> 5] >> (bit & 31)) & 1;
}

static int replan(int c, const char *why)
{
    uint8_t *r = record(c), *a = town_actor(c), *t;
    void *tick;
    uint8_t st;
    if (!s_okReplan || !r || !a || !field_ok() || mp_local_scene(0) || remote_party(c) || s_busyChar == c) return 0;
    if (s_cl[c].claimed || s_chr[c].castMode == CAST_FOLLOW || s_chr[c].castMode == CAST_HIDE) return 0;   /* a scene's (this PC's or its owner's) */
    if (!nav_room_ok(room_id() < 0x40 ? room_id() & ~3u : room_id())) return 0;   /* no navigation here: its walk would have no path */
    if (AT(uint32_t, a, 84) != room_id()) return 0;
    if (AT(uint16_t, r, R_FLAGS20) & 4) return 0;
    if (AT(uint32_t, r, R_FLAGS48) & (4u | 0x20000000u)) return 0;
    if (story_held(r)) return 0;   /* the third branch would clear the story's park (+48 0x1080, 0x2000, 0x10000) */
    if ((AT(uint32_t, r, R_FLAGS52) & 0x1000) || (r[R_FLAGS228] & 1) || (st = r[R_STATE]) > 15) return 0;
    t = AT(uint8_t *, r, R_TASK);
    if (!t || AT(uint8_t *, t, T_WORK) != r || (AT(uint32_t, t, T_FLAGS) & TF_KILL)) return 0;
    tick = AT(void *, t, T_TICK);
    if (tick != RF4(NPC_RVA_NpcSchedule_Tick) && tick != RF4(NPC_RVA_NpcSchedule_TickActorBehavior)) return 0;
    __try {
        if (fest_branch(a)) return 0;
        AT(int32_t, r, R_X) = AT(int32_t, a, A_X);   /* the record position too (no actor: the schedule steps it) */
        AT(int32_t, r, R_Y) = AT(int32_t, a, A_Y);
        ((ApplyStateFn)RF4(NPC_RVA_Npc_ApplyScheduleState))((uint16_t)c, st);
    } __except (mp_fault_filter(GetExceptionInformation(), "npcs", "re-planning a villager this PC takes over", "turned off")) {
        s_okReplan = 0;
        mp_log("npcs: the fault was in villager %d", c);
        return 0;
    }
    mp_log("npcs: villager %d: this PC drives it now (%s); its schedule re-planned from where it stands%s", c, why,
           s_chr[c].forced ? " (it was spawned here for the stream: it stays)" : "");
    s_chr[c].forced = 0;   /* the record is this PC's own again: nothing for unforce to put back */
    return 1;
}

/* scene: a scene of this PC's own runs (mp_local_scene(0): g_currentScene, or the scene VM busy with
 * anything but a plain villager talk). Its villagers are the local game's: a story map scene that
 * teleports a villager in and walks it to the player (Forte's "Are you going somewhere?" at the castle
 * gate, bank 212 StoryMapScene, map 44 chapter 40) runs on the VM only; with g_currentScene alone the
 * mirror hid Forte (the authority's world does not have her on this map) and the scene waited on her
 * walk until the other player left the map (2026-10-21). */
static void modes_tick(int role, int fok, uint16_t room)
{
    int c, i, scene = mp_local_scene(0);
    int follow = role == 2 && stream_fresh();
    /* hook every town villager on this map; forget hooks whose actor is no longer one */
    for (i = 0; i < MAX_HOOK; i++) {
        Hook *h = &s_hook[i];
        if (!h->actor || h->orphan) continue;
        if (town_actor(h->chr) != h->actor) unhook(h, "no longer a town villager here");
        else hook_refresh(h);
    }
    for (c = 1; c < NPC_CHARS; c++) {
        uint8_t *a = town_actor(c);
        Hook *h;
        int mode = MODE_PASS, holdFor = -1, cm, castFollow = 0, owner = NPC_NOBODY;
        uint64_t bit = 1ull << c;
        Chr *ch = &s_chr[c];
        s_modeWhy = "";
        /* scene cast: whose version of this villager is shown here (castrules.h cast_mode). castFollow 1 = its
         * owner is this place's authority (its NK_STATES carry it), 2 = the owner's own cast stream */
        cm = cast_mode_of(c, room);
        ch->castMode = (int8_t)cm;
        ch->castSrc = -1;
        if (cm == CAST_FOLLOW) {
            owner = s_cOwner[c];
            if (role == 2 && s_src == owner) castFollow = follow ? 1 : 0;
            else if (cast_fresh(owner)) { castFollow = 2; ch->castSrc = (int8_t)owner; }
        }
        if (role == 1 && ch->heldBy >= 0) {   /* holds end without refresh, or when the talker is gone */
            int slot = slot_of_player(ch->heldBy);
            if (s_tick - ch->heldRx >= HOLD_TIMEOUT || !puppet_actor(slot)) { mp_log("npcs: hold of villager %d by player %d timed out", c, ch->heldBy + 1); ch->heldBy = -1; }
        } else if (role != 1) ch->heldBy = -1;
        if (!a) {
            if (fok && !scene) {
                if (castFollow == 2) { if (s_cc[owner].rosterValid && (s_cc[owner].roster & bit)) try_spawn(c, room); }   /* the owner's scene has it here */
                else if ((cm == CAST_NONE || castFollow == 1) && follow && s_rosterValid && (s_roster & bit)) try_spawn(c, room);
            }
            continue;
        }
        if (!fok) continue;   /* fade or arrival: keep whatever mode it has */
        {
            uint8_t held = (uint8_t)story_held(record(c));
            if (held != ch->storyHeld) {
                ch->storyHeld = held;
                mp_log("npcs: villager %d %s", c, held ? "parked here by this PC's story (LockNpcPose): this PC's game drives it"
                                                       : "no longer parked by this PC's story");
            }
        }
        /* parked by this PC's story between its scenes (the intro's Volkanon and Clorica): the story waits for it
         * on this spot (a talk, the next scene). Followed, it walked off with the authority's schedule; hidden (not
         * on the authority's map) it could not be talked to: a soft lock (2026-10-21). The authority streams it as
         * usual, so a parked villager of the authority's own story stands still for everyone. */
        /* A scene of this PC's own addresses it, or a hold it left lasts (cast PASS: the story park above is one of
         * those holds): this PC's game drives it, whatever else (a second claimant drives its own copy while its
         * scene needs it). Another player's scene has it: that player's version (FOLLOW its stream), or nothing
         * when it is with that player on another map. */
        if (ch->storyHeld || cm == CAST_PASS) mode = MODE_PASS;
        else if (remote_party(c) && !(s_busyChar == c) && !scene) { mode = MODE_HIDE; s_modeWhy = "in another player's party"; }
        else if (cm == CAST_HIDE) { mode = MODE_HIDE; s_modeWhy = "with the player whose scene has it, on another map"; }
        else if (cm == CAST_FOLLOW) {
            Hook *k = hook_of(a);
            uint64_t ros = castFollow == 2 ? s_cc[owner].roster : s_roster;
            uint32_t absent = castFollow == 2 ? ch->cAbsentSince : ch->absentSince;
            uint32_t since = castFollow == 2 ? s_cc[owner].since : s_srcSince;
            mode = (k && k->mode != MODE_HOLD) ? k->mode : MODE_PASS;   /* no stream from the owner yet: as it is */
            if (castFollow && (ros & bit)) {
                NpcState s; float at; uint32_t st; int br;
                if (sample(c, &s, &at, &st, &br)) mode = (s.flags & NSF_HIDDEN) ? MODE_HIDE : MODE_FOLLOW;
                if (mode == MODE_HIDE) s_modeWhy = "hidden in the scene of the player who has it";
            } else if (castFollow && absent && s_tick - absent >= ABSENT_HIDE && s_tick - since >= STREAM_SETTLE) {
                mode = MODE_HIDE;
                s_modeWhy = "not on the map of the player whose scene has it";
                if (ch->forced) { unforce(c, "the scene's owner does not have it here"); continue; }
            }
        }
        else if (s_busyChar == c || scene) mode = MODE_PASS;   /* my talk / my cutscene: the local game drives it */
        /* not while this PC's own scene runs: a story scene that walks the villager (the Clorica
         * tutorial) waited forever on a villager held for another player's talk (2026-10-21) */
        else if (role == 1 && ch->heldBy >= 0 && !vm_scene_on()) { mode = MODE_HOLD; holdFor = ch->heldBy; }
        else if (follow) {
            if (s_roster & (1ull << c)) {
                NpcState s; float at; uint32_t st; int br;
                if (sample(c, &s, &at, &st, &br)) mode = (s.flags & NSF_HIDDEN) ? MODE_HIDE : MODE_FOLLOW;
                if (mode == MODE_HIDE) s_modeWhy = "hidden on the authority (node hidden or script-hidden)";
            } else if (ch->absentSince && s_tick - ch->absentSince >= ABSENT_HIDE && s_tick - s_srcSince >= STREAM_SETTLE) {
                mode = MODE_HIDE;   /* the authority does not have it on this map */
                s_modeWhy = "not in the authority's roster for 1.5 s";
                if (ch->forced) { unforce(c, "the authority does not have it here"); continue; }
            }
        }
        {
            int isNear = role == 1 && near_puppet(a);
            h = hook_of(a);
            if (!h && mode == MODE_PASS && !isNear) continue;   /* nothing to do: leave the actor untouched */
            if (!h) h = hook_actor(a, c);
            if (!h) continue;
            /* from the stream to this PC's own schedule (not for this player's talk or a scene here, which
             * hand it back to the stream afterwards): re-planned from where it stands. Not while the stream
             * runs and only this villager left its roster (the authority's left this map: unforce, ABSENT_HIDE) */
            if (h->mode == MODE_FOLLOW && mode == MODE_PASS && !follow && !scene && s_busyChar != c)
                replan(c, role != 2 ? "this PC is no longer a mirror here" : "the stream stopped");
            if (h->actor != a) continue;   /* the re-plan let the actor go (npc_destroy freed the entry) */
            set_mode(h, mode, holdFor);
            set_near(h, isNear);
            if (mode == MODE_FOLLOW) { __try { outfit_sync(h, a); } __except (mp_fault_filter(GetExceptionInformation(), "npcs", "villager outfits", "outfits follow the local schedule from now on")) { s_okOutfit = 0; } }
            else if (role != 2 && !scene && h->outfitOurs && !s_cl[c].claimed) { __try { outfit_restore(h, a); } __except (mp_fault_filter(GetExceptionInformation(), "npcs", "villager outfits", "restoring an outfit faulted; outfits follow the local schedule from now on")) { s_okOutfit = 0; h->outfitOurs = 0; } }
            /* emote balloons (emote_up): none floats over a villager hidden here; one up here but not on the
             * streamed villager for EMOTE_STALE ticks is taken down (the authority took its own down) */
            __try {
                if (mode == MODE_HIDE && emote_up(a)) emote_down(h, a, "hidden here");
                else if (mode == MODE_FOLLOW && emote_up(a)) {
                    NpcState s; float at; uint32_t st; int br;
                    if (sample(c, &s, &at, &st, &br) && !(s.flags & NSF_EMOTE)) {
                        if (!h->emoteOffAt) h->emoteOffAt = s_tick ? s_tick : 1;
                        else if (s_tick - h->emoteOffAt >= EMOTE_STALE) emote_down(h, a, "not up on the streamed villager");
                    } else h->emoteOffAt = 0;
                } else h->emoteOffAt = 0;
            } __except (EXCEPTION_EXECUTE_HANDLER) { h->emoteOffAt = 0; }
        }
    }
}

/* Minimap_UpdateNpcIcons (+0x13C680, run by MiniMap_Tick) draws each villager record's face icon at its
 * actor (or record) position unless record +52 bit 0x800 (Script_VMOp_SetNpcVisibleFlag, op 248; a synced
 * field, not touched here) or record +48 bit 0x10000000 is set (the test at +0x13CBFF; record +48 is runtime
 * state: neither saved nor synced). A villager hidden here (MODE_HIDE) gets the +48 bit, so its icon goes the
 * game's own way; it is cleared as soon as the villager is shown again, unhooked, or nobody shares the world.
 * Re-asserted every tick. The game writes that bit too: Npc_LoadOrPrepareById (+0x229EB0) sets it with the
 * cast-hidden bit 0x20000000 (SetSceneCast 230/231 for the villagers a scene leaves out) and clears both,
 * Npc_TeleportToCoords (+0x1FEB50) clears both (mask 0xCFFFFFFF). A bit the game had set before this file set
 * it (mmGame), or that goes with 0x20000000 now, is the game's and stays when this file lets go (before
 * 2026-10-21 a scene's cast-hidden villagers came back on the minimap). */
static void minimap_tick(int allow)
{
    int c;
    for (c = 1; c < NPC_CHARS; c++) {
        uint8_t *r = record(c), *a = r ? AT(uint8_t *, r, R_ACTOR) : NULL;
        Hook *h = allow ? hook_of(a) : NULL;
        int want = h && !h->orphan && h->mode == MODE_HIDE;
        if (!r) { s_chr[c].mmHidden = 0; continue; }
        if (want) {
            if (!s_chr[c].mmHidden) {
                s_chr[c].mmGame = (AT(uint32_t, r, R_FLAGS48) & R_MM_NOICON) != 0;
                mp_log("npcs: villager %d off this minimap", c);
            }
            AT(uint32_t, r, R_FLAGS48) |= R_MM_NOICON;
            s_chr[c].mmHidden = 1;
        } else if (s_chr[c].mmHidden) {
            if (!s_chr[c].mmGame && !(AT(uint32_t, r, R_FLAGS48) & 0x20000000u)) AT(uint32_t, r, R_FLAGS48) &= ~R_MM_NOICON;
            s_chr[c].mmHidden = 0;
            s_chr[c].mmGame = 0;
            mp_log("npcs: villager %d back on this minimap", c);
        }
    }
}

/* ---------------------------------------------------------------- API */

int npcs_install(uint8_t msg_type)
{
    int i;
    char v[8];
    s_ok = 0;
    relations_install();   /* romance and family are the host's on a guest (relations.c); independent of the sync below */
    for (i = 0; i < (int)(sizeof s_sig / sizeof s_sig[0]); i++) {
        if (memcmp(RF4(s_sig[i].rva), s_sig[i].b, s_sig[i].n)) {
            mp_log("npcs: %s at +%X has unexpected bytes; villager sync disabled", s_sig[i].name, s_sig[i].rva);
            return 0;
        }
    }
    s_okDismiss = !memcmp(RF4(s_sigDismiss.rva), s_sigDismiss.b, s_sigDismiss.n);
    if (!s_okDismiss) mp_log("npcs: %s at +%X has unexpected bytes; a doubly recruited villager stays in both parties", s_sigDismiss.name, s_sigDismiss.rva);
    {
        const uint8_t *o = (const uint8_t *)RF4(NPC_RVA_Actor_ApplyNpcOutfitVariant);
        s_okOutfit = (o[0] == 0x48 || o[0] == 0xE9) && !memcmp(o + 5, s_sigOutfitTail, sizeof s_sigOutfitTail);
        if (!s_okOutfit) mp_log("npcs: Actor_ApplyNpcOutfitVariant at +%X has unexpected bytes; villagers' outfits follow the local schedule", NPC_RVA_Actor_ApplyNpcOutfitVariant);
    }
    s_okReplan = !memcmp(RF4(NPC_RVA_Npc_ApplyScheduleState), s_sigApplyState, sizeof s_sigApplyState);
    if (!s_okReplan) mp_log("npcs: Npc_ApplyScheduleState at +%X has unexpected bytes; villagers keep this PC's old schedule state when it takes over", NPC_RVA_Npc_ApplyScheduleState);
    if (GetEnvironmentVariableA("RF4MP_NPC_NOSPAWN", v, sizeof v) > 0) s_spawnOn = 0;
    s_msgType = msg_type;
    memset(s_hook, 0, sizeof s_hook);
    memset(s_chr, 0, sizeof s_chr);
    for (i = 0; i < NPC_CHARS; i++) { s_chr[i].heldBy = -1; s_chr[i].cringSrc = -1; s_chr[i].castSrc = -1; }
    memset(s_owner, NPC_NOBODY, sizeof s_owner);
    s_ok = 1;
    chat_install();
    cast_install();
    mp_log("npcs: installed (state %u bytes, message up to %d; spawning %s)", (unsigned)sizeof(NpcState), NPC_MSG_MAX, s_spawnOn ? "on" : "off");
    return 1;
}

/* ---------------------------------------------------------------- the host's placements (NK_PLACES) */
#define PLACES_EVERY   60         /* ticks between the host's sends (1 s) */
#define PLACES_SNAP    64         /* script units (8 per map tile): a shown villager this far from the host's spot is put there */
#define R_MOVE         72         /* +72..+91 the move command */
#define R_FACING       200        /* u16: the spawn facing */
static uint32_t s_placesN, s_placesRoomN, s_placesLogAt, s_placesGone, s_placesSnap;

static void places_tick(int session)
{
    uint8_t buf[sizeof(NpcMsgHdr) + NPC_MAX_PLACES * sizeof(NpcPlace)];
    int c, n = 0;
    if (!session || me() != 0 || !field_ok() || s_tick % PLACES_EVERY != 0) return;
    for (c = 1; c < NPC_CHARS; c++) {
        uint8_t *r = record(c);
        NpcPlace *p = (NpcPlace *)(buf + sizeof(NpcMsgHdr)) + n;
        if (r) {
            uint8_t *a = town_actor(c);
            p->char_id = (uint8_t)c;
            p->moving = (AT(uint16_t, r, R_FLAGS20) & 8) != 0;
            p->room = AT(uint16_t, r, R_ROOM);
            p->x = AT(int32_t, r, R_X);
            p->y = AT(int32_t, r, R_Y);
            p->facing = AT(uint16_t, r, R_FACING);
            if (a) {   /* shown here: the record's position is the one it was spawned at, the actor walks on */
                p->room = room_id();
                p->x = AT(int32_t, a, A_X);
                p->y = AT(int32_t, a, A_Y);
                p->facing = AT(uint16_t, a, A_FACING);
            }
            p->delay = AT(uint16_t, r, R_MOVE_DELAY);
            memcpy(p->move, r + R_MOVE, sizeof p->move);
            n++;
        }
        if (n && (n == NPC_MAX_PLACES || c == NPC_CHARS - 1)) {
            fill_hdr((NpcMsgHdr *)buf, NK_PLACES, NPC_NOBODY, (uint8_t)n);
            mp_npc_send_all(buf, (int)(sizeof(NpcMsgHdr) + n * sizeof(NpcPlace)));
            n = 0;
        }
    }
}

static void on_places(int from, const uint8_t *msg, int len)
{
    const NpcMsgHdr *h = (const NpcMsgHdr *)msg;
    const NpcPlace *p = (const NpcPlace *)(msg + sizeof *h);
    uint16_t room = room_id();
    int i, hostHere = h->room == room && h->place == monsters_place_key();
    if (from != 0 || me() == 0 || !field_ok() || len < (int)(sizeof *h + h->count * sizeof *p) || h->count > NPC_MAX_PLACES) return;
    for (i = 0; i < h->count; i++, p++) {
        int c = p->char_id;
        uint8_t *r = record(c), *a;
        if (!r) continue;
        if (s_chr[c].forced || s_chr[c].heldBy >= 0 || s_cl[c].claimed) continue;
        if (s_ownersValid && s_owner[c] != NPC_NOBODY) continue;             /* in someone's party */
        if (s_cValid && s_cOwner[c] != NPC_NOBODY) continue;                 /* in someone's scene */
        if ((AT(uint32_t, r, R_FLAGS48) & (4 | R_STORY_LOCK)) || (AT(uint16_t, r, R_FLAGS20) & 4)) continue;
        if (AT(void *, r, R_ACTOR)) {
            /* shown on this map. With the host here its stream drives it (npc_role); without, this PC's own
             * schedule did, from its own rolls: it follows the host's placement instead */
            if (hostHere || npc_role(NULL) != 1 || !(a = town_actor(c)) || !field_ok() || mp_local_scene(1)) continue;   /* a mirror follows its stream */
            if (p->room != room) {
                /* the host has it on another map: it walks off here the game's way. An actor whose map id (+0x54)
                 * is not the current room gets control 0x40000000 (Actor_RecomputePerFrameVisibilityFlags +0x9FA70)
                 * and NpcSchedule_TickActorSpawnAndPlace (+0x22BDF0) destroys it and goes back to the record */
                AT(uint16_t, r, R_ROOM) = p->room;
                AT(int32_t, r, R_X) = p->x;
                AT(int32_t, r, R_Y) = p->y;
                AT(uint16_t, r, R_FACING) = p->facing;
                AT(uint32_t, a, A_ROOM) = p->room;
                s_placesGone++;
                continue;
            }
            /* the host has it here too: walk to the host's target; far off (another PC's walk took it
             * elsewhere), put it where the host has it */
            AT(uint16_t, r, R_MOVE_DELAY) = p->delay;
            memcpy(r + R_MOVE, p->move, sizeof p->move);
            AT(uint16_t, r, R_FLAGS20) = (uint16_t)((AT(uint16_t, r, R_FLAGS20) & ~8) | (p->moving ? 8 : 0));
            {
                int32_t dx = (AT(int32_t, a, A_X) - p->x) >> 12, dy = (AT(int32_t, a, A_Y) - p->y) >> 12;
                if (dx * dx + dy * dy > PLACES_SNAP * PLACES_SNAP) {
                    memcpy(a + A_PREV, a + A_X, 8);
                    AT(int32_t, a, A_X) = p->x;
                    AT(int32_t, a, A_Y) = p->y;
                    AT(uint16_t, a, A_FACING) = p->facing;
                    s_placesSnap++;
                }
            }
            continue;
        }
        if (hostHere && p->room == room) continue;                           /* the host shows it here: its stream spawns it */
        if (AT(uint16_t, r, R_ROOM) != p->room) s_placesRoomN++;
        AT(uint16_t, r, R_ROOM) = p->room;
        AT(int32_t, r, R_X) = p->x;
        AT(int32_t, r, R_Y) = p->y;
        AT(uint16_t, r, R_FACING) = p->facing;
        AT(uint16_t, r, R_MOVE_DELAY) = p->delay;
        memcpy(r + R_MOVE, p->move, sizeof p->move);
        AT(uint16_t, r, R_FLAGS20) = (uint16_t)((AT(uint16_t, r, R_FLAGS20) & ~8) | (p->moving ? 8 : 0));
        s_placesN++;
    }
    if ((s_placesRoomN || s_placesGone || s_placesSnap) && s_tick - s_placesLogAt >= 1800) {
        mp_log("npcs: from the host's placements in the last 30 s: %u records (%u moved to another map), %u shown here sent "
               "away, %u shown here put back on the host's spot", s_placesN, s_placesRoomN, s_placesGone, s_placesSnap);
        s_placesN = s_placesRoomN = s_placesGone = s_placesSnap = 0;
        s_placesLogAt = s_tick;
    }
}

void npcs_tick(void)
{
    int role, streamFrom = -1, fok, session;
    uint16_t room;
    uint32_t place;
    if (!s_ok) return;
    s_tick++;
    if (!mp_world_ready()) {   /* the title: the next load rebuilds the records from its save */
        int c;
        if (s_room) npcs_world_unloading();
        for (c = 0; c < NPC_CHARS; c++) { s_chr[c].forced = 0; s_chr[c].mmHidden = 0; }   /* nothing of this world to put back */
        return;
    }
    cast_hook_tick();
    cast_local_tick();
    room = room_id();
    place = monsters_place_key();
    if (room != s_room || place != s_place) {
        int c;
        unforce_all("room changed");
        unhook_all("room changed");   /* the transition destroyed the old actors; survivors get their hooks back */
        stream_reset(-1);
        for (c = 0; c < NPC_CHARS; c++) { s_chr[c].spawnTries = 0; s_chr[c].spawnAt = 0; s_chr[c].lastValid = 0; s_chr[c].heldBy = -1; }
        s_room = room;
        s_place = place;
    }
    session = mp_others_present();
    party_tick(session);
    rooms_tick(session);
    places_tick(session);
    cast_net_tick(session);
    cast_second_toast();
    gate_tick(session);
    if (!session) {
        int i, any = 0;
        for (i = 0; i < MAX_HOOK; i++)
            if (s_hook[i].actor && !s_hook[i].orphan && s_hook[i].mode == MODE_FOLLOW && town_actor(s_hook[i].chr) == s_hook[i].actor)
                replan(s_hook[i].chr, "nobody shares the world");
        for (i = 0; i < MAX_HOOK; i++) any |= s_hook[i].actor && !s_hook[i].orphan;
        if (any) unhook_all("nobody shares the world");
        unforce_all("nobody shares the world");
        minimap_tick(0);
        s_ownersValid = 0;
        stream_reset(-1);
        return;
    }
    role = npc_role(&streamFrom);
    if (role != s_role) {
        mp_log("npcs: room %u villager role %s", room, role == 1 ? "authority" : role == 2 ? "mirror" : "off");
        s_role = role;
    }
    if (role != 2 || streamFrom != s_src) { if (s_src >= 0 || s_haveNewest) stream_reset(role == 2 ? streamFrom : -1); }
    fok = field_ok();
    busy_tick(role, streamFrom);
    if (role == 2) advance_clock();
    {   /* the scene owners' cast streams play on their own clocks */
        int p;
        for (p = 0; p < 4; p++) if (cast_fresh(p)) clock_step(&s_cc[p].play, &s_cc[p].playValid, &s_cc[p].ad, s_cc[p].newest);
    }
    busy_toast_tick();
    modes_tick(role, fok, room);
    /* after modes_tick: a followed villager spawned here for the stream was re-planned there and is this PC's
     * own now (replan); the rest go back to this PC's schedule (during a fade modes_tick changes nothing:
     * wait for the field, a room change unforces on its own) */
    if (role != 2 && fok) unforce_idle(role == 1 ? "this PC runs the room now" : "no villager role");
    if (role == 2) events_tick(fok);
    else s_nmev = 0;
    minimap_tick(1);
    if (role == 1 && fok && mp_map_others() > 0 && s_tick % NPC_SEND_EVERY == 0) auth_send();
    if (fok) cast_send(role);
}

void npcs_on_message(int from_player, const uint8_t *msg, int len)
{
    const NpcMsgHdr *h = (const NpcMsgHdr *)msg;
    if (!s_ok || !msg || len < (int)sizeof *h || h->version != NPC_VER || !mp_world_ready()) return;
    if (from_player < 0 || from_player >= 4 || from_player == me()) return;
    switch (h->kind) {
    case NK_PARTY:  on_party(from_player, msg, len); return;
    case NK_OWNERS: on_owners(from_player, msg, len); return;
    case NK_ROOMS:  on_rooms(from_player, msg, len); return;
    case NK_CLAIM:  on_claim(from_player, msg, len); return;
    case NK_CLAIMS: on_claims(from_player, msg, len); return;
    case NK_PLACES: on_places(from_player, msg, len); return;
    default: break;
    }
    if (h->room != room_id() || h->place != monsters_place_key()) return;   /* another place */
    switch (h->kind) {
    case NK_STATES: on_states(from_player, msg, len); break;
    case NK_BUSY:   on_busy(from_player, msg, len); break;
    default: break;
    }
}

void npcs_presave(void) { if (s_ok) unforce_all("saving"); }

void npcs_world_unloading(void)
{
    /* the game tears the task tree down; npc_destroy still runs per actor and frees its entry */
    int i, c;
    if (s_ok && mp_world_ready()) {
        /* Shift+F10: the session ends but this world plays on. Orphaned, a villager held for a remote talk
         * kept its schedule parked for good (the schedule task outlives the map), a hidden one stayed
         * invisible and records spawned for the stream kept another PC's room: every villager goes back
         * to this PC as when nobody shares the world */
        __try {
            for (i = 0; i < MAX_HOOK; i++)
                if (s_hook[i].actor && !s_hook[i].orphan && s_hook[i].mode == MODE_FOLLOW && town_actor(s_hook[i].chr) == s_hook[i].actor)
                    replan(s_hook[i].chr, "the session ended");
            unhook_all("the session ended");
            unforce_all("the session ended");
        } __except (EXCEPTION_EXECUTE_HANDLER) { mp_log("npcs: fault while giving the villagers back at the session end"); }
    }
    for (i = 0; i < MAX_HOOK; i++) if (s_hook[i].actor) { s_hook[i].orphan = 1; s_hook[i].schedTask = NULL; }
    stream_reset(-1);
    for (c = 0; c < NPC_CHARS; c++) {
        s_chr[c].heldBy = -1; s_chr[c].lastValid = 0; s_chr[c].spawnTries = 0; s_chr[c].spawnAt = 0;
        memset(s_chr[c].cring, 0, sizeof s_chr[c].cring); s_chr[c].cringSrc = -1; s_chr[c].castSrc = -1; s_chr[c].castMode = CAST_NONE;
        s_chr[c].clastValid = 0; s_chr[c].touchedSinceForce = 0;
    }
    /* this world's scenes and holds are gone (the next world's records are new): every claim ends; the host
     * hears it with the next NK_CLAIM (or times it out) */
    memset(s_cl, 0, sizeof s_cl);
    memset(s_cc, 0, sizeof s_cc);
    s_runTouched = s_gateTouched = s_myPin = s_myEngage = s_myDelay = 0;
    s_gateValid = 0;
    s_room = 0;
    s_place = 0;
    s_role = 0;
    s_busyChar = 0;
    s_busySentChar = 0;
    s_busySentTo = -1;
    s_partySentAt = s_tick - PARTY_RESEND;   /* re-announce the party at once after the next load (the
                                                host forgets a guest's claims when it loads) */
}

void npcs_forget_player(int player)
{
    int c;
    if (!s_ok || player < 0 || player >= 4) return;
    for (c = 0; c < NPC_CHARS; c++) if (s_chr[c].heldBy == player) s_chr[c].heldBy = -1;
    if (player == s_src) stream_reset(-1);
    if (me() == 0 && player != 0) host_party_update(player, 0, s_pseq[player]);
    if (me() != 0 && player == 0) { s_ownersValid = 0; memset(s_owner, NPC_NOBODY, sizeof s_owner); }
    s_rooms[player].valid = 0;
    /* scene cast: a player who left releases everything its scenes held */
    memset(&s_cc[player], 0, sizeof s_cc[player]);
    for (c = 1; c < NPC_CHARS; c++) if (s_chr[c].cringSrc == player) { memset(s_chr[c].cring, 0, sizeof s_chr[c].cring); s_chr[c].cringSrc = -1; }
    if (me() == 0 && player != 0) {
        s_chActive[player] = 0;
        if (cast_host_forget(&s_ch, player)) mp_log("npcs: player %d left; its scenes' villagers are free", player + 1);
        memset(s_chVroom[player], 0xFF, sizeof s_chVroom[player]);
        s_chProom[player] = NPC_ROOM_UNKNOWN;
        s_chDirty = 1;
    }
    if (me() != 0 && player == 0) { s_cValid = 0; memset(s_cOwner, NPC_NOBODY, sizeof s_cOwner); }
}

int npcs_villager_hidden(uint16_t c)
{
    uint8_t *r, *a;
    Hook *h;
    if (!s_ok || c == 0 || c >= NPC_CHARS || !(r = record(c)) || !(a = AT(uint8_t *, r, R_ACTOR))) return 0;
    h = hook_of(a);
    return h && !h->orphan && h->mode == MODE_HIDE;
}

int npcs_scene_owner(uint16_t c)
{
    if (!s_ok || c == 0 || c >= NPC_CHARS || s_chr[c].castMode != CAST_FOLLOW || !s_cValid || !(s_cActive & (1ull << c))) return -1;
    return s_cOwner[c] < 4 ? s_cOwner[c] : -1;
}
