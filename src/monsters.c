/* monsters.c: shared field/dungeon monsters (v2). See monsters.h, docs_monsters.md and DESIGN.md.
 *
 * Game structures used (all verified in the RF4S.exe IDB, read-only):
 *   gate_mng work = *g_activeKillAggregateList (+0xE9ABE8), 0x78 bytes (GateMng_Init +0x1E61D0):
 *     +0 / +8   gate behaviour work of gate slot 0 / 1 (Encounter_SpawnMonsterFromTemplate returns it)
 *     +16..+95  the map's 10 "kill list" monster actors (Companion_AcquireTarget fills them,
 *               Encounter_TickMonsterSpawnSlots reaps them)
 *     +96 u8    gate slot cursor, +97 u8 live kill-list count, +98 u16 spawn request (room id
 *               written by Scene_FinalizeMajorTransition, consumed by the first spawn), +100 u32
 *               respawn countdown, +104 the gate_mng Task_t (Game_BootMainWorld +0x8322C).
 *   gate behaviour work (CompanionAI_t, 0xF0 bytes, child task of the gate actor's task, tick
 *   Companion_TickAI +0x1E7870):
 *     +0 gate actor, +8 u32 Gen pattern index, +12 u32 entry index, +16 header copy (u8 +2 count_min,
 *     +3 count_max, u16 +4 delay, u8 +7 teleports), +24..+48 heap tables unpacked from the Gen record,
 *     +56 u16 ai_state, +58 u16 action_timer, +60 u8 wave quota, +61 u8 wave spawn index,
 *     +64..+143 10 spawn-slot records (8 B), +144 10 x Actor_t* (this gate's monsters),
 *     +224 u8 kill quota target, +225 u8 engaged count, +226 u8 state flags, +227 ramp, +228 paralyzed,
 *     +234 u16 room.
 *   The gate_mng task's tick (+0x38) is Encounter_TickMonsterSpawnSlots (+0x1E6240); it is swapped at
 *   runtime for gate_tick() below (no code bytes change).
 *   Monster AI ctx = actor +0x128 (MonsterScript_SpawnTaskAndLoadScript +0x1C6120: the script task is
 *   a child of the actor's task, its work = the ctx): +0 actor, +8 target, +0x18 leader (the gate),
 *   +0x28 flags (bit 3 = wild: target scan over the party). */
#include <windows.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>
#include "rf4s.h"
#include "patch.h"
#include "puppet.h"
#include "monsters.h"

/* pvp.c (export, see docs_monsters.md section 7): the pair-handler callback. The callback returns
 * 0 = not mine (pvp.c calls the original handler), 1 = handled and counted (return 0 to the game:
 * ring entry + "connected" bit), 2 = handled and rejected (return 1: nothing recorded). */
typedef int (__fastcall *MonPairCb)(void *atk_vol, void *target_vol);
extern void pvp_set_monster_hit_cb(MonPairCb cb);

/* ---------------------------------------------------------------- RF4S.exe RVAs */
#define MON_RVA_g_playerActor            0xE15078
#define MON_RVA_g_gameMainTask           0xE12878
#define MON_RVA_g_currentMapTask         0xE15188
#define MON_RVA_g_currentScene           0xE98FA8
#define MON_RVA_g_globalGameStateFlags   0xE94F6C
#define MON_RVA_g_currentRoomId          0x9EC578
#define MON_RVA_g_hitTaskScratchState    0xE9E778   /* -> +0 pool (256 ptrs), +0x30 u16 count */
#define MON_RVA_g_activeKillAggregateList 0xE9ABE8  /* -> gate_mng work (NULL outside a world) */
#define MON_RVA_g_minimapTask            0xE95C50   /* -> task, work +52 u8 = encounter zone index */
#define MON_RVA_g_encounterArchiveTable  0x4DB1E0   /* u16 pairs {first room, first Gen archive} per zone */

#define MON_RVA_Encounter_TickMonsterSpawnSlots   0x1E6240  /* gate_mng tick (work) */
#define MON_RVA_Monster_PickClosestVisibleTarget  0x1C6A70  /* (ctx) -> Actor* */
#define MON_RVA_PickSite_Revalidate               0x1CA6E7  /* E8 in Monster_TickValidateOrAcquireTarget (target held) */
#define MON_RVA_PickSite_Acquire                  0x1CA7E5  /* E8 in Monster_TickValidateOrAcquireTarget (no target) */
#define MON_RVA_Actor_SpawnAtPos                  0x15A4E0  /* (parent, char, mode, x_q12, y_q12) -> Task_t* */
#define MON_RVA_Actor_AdvanceLevelByDays          0xB32D0   /* (actor, levels) */
#define MON_RVA_Actor_SyncSceneNodeTransformAndAnim 0xA0F60 /* (actor) */
#define MON_RVA_Actor_ApplyAnimArchiveToWidget    0x1B6390  /* (model, archive) */
#define MON_RVA_nsFileArchive_Load                0x241A50  /* (index, flags, -, -) -> data */
#define MON_RVA_nsFileArchive_Release             0x241B80  /* (index, 0) */
#define MON_RVA_Task_MarkForDestruction           0xA17A0   /* (actor) tick -> Actor_TickPendingDestroyCountdown */
#define MON_RVA_Actor_OnDefeatedCleanup           0xA8E00   /* (actor) XP, drops, PP, death fx, destroy */
#define MON_RVA_Actor_TickPendingDestroyCountdown 0xA1850
#define MON_RVA_Monster_TickExpandThenFadeAwayDeath 0xA97C0
#define MON_RVA_Combat_ResolveHit                 0xA2A50   /* (attack_vol, target_vol) -> 0 applied */
#define MON_RVA_HitTask_Register                  0x243000  /* (vol) */
#define MON_RVA_Action_TriggerAttacker            0xB55B0   /* (task, kind, payload[112]) */
#define MON_RVA_DamageNumber_Spawn                0xB57F0
#define MON_RVA_Player_CheckStatusFlag            0xB24C0
#define MON_RVA_Sfx_PlayAtWorldPos                0xA4770
#define MON_RVA_Monster_DistanceToTarget          0x23AA70  /* (int *pos_a, int *pos_b) -> sub-units (octagonal) */
#define MON_RVA_Math_Atan2_Q12                    0x1B1900  /* (dx, dy) -> u16 angle */
#define MON_RVA_Monster_PlaySpawnEntryFxAndSfx    0x15C970  /* (actor) */
#define MON_RVA_Actor_DestroyAndFreeResources     0x9EDC0   /* Actor_AllocTask's default task +0x50 */
/* v2 */
#define MON_RVA_Npc_FinalizeTeleportAndNotify     0x15EB80  /* a fresh monster's state tick and anim-end callback */
#define MON_RVA_MonsterScript_SpawnTask           0x1C6120  /* ({parent task, actor, leader, mode}) -> script task */
#define MON_RVA_MonsterScript_RunnerTick          0x1C65A0  /* the script task's tick */
#define MON_RVA_MonsterScript_ResetContextState   0x1C62E0  /* (ctx) */
#define MON_RVA_Encounter_SpawnMonsterFromTemplate 0x1E5990 /* (template, archive) -> gate behaviour work */
#define MON_RVA_Companion_TickAI                  0x1E7870  /* the gate behaviour task's tick */
#define MON_RVA_Actor_CollideAndPushPairApart     0xA1AC0   /* body volume +0x98 handler (push apart) */
#define MON_RVA_MonsterTame_Roll                  0x96F30   /* (monster, item record) -> -1 / 24..179 / 192 */
#define MON_RVA_MonsterTame_Stash                 0x15E770  /* (monster, roll) reaction + finalize tick */
#define MON_RVA_MonsterFarm_HandlePet             0x1E3FC0  /* (actor) -> 1 handled */
#define MON_RVA_TameSite_Give                     0x166E0F  /* E8 -> Roll in Player_TickFieldInteraction (give in hand) */
#define MON_RVA_TameSite_Throw                    0xA43DB   /* E8 -> Roll in Combat_IsImmuneToHit (thrown food) */
#define MON_RVA_PetSite                           0x174EBD  /* E8 -> HandlePet in Player_TickBrushOrShearPet */
#define MON_RVA_Actor_PostTickEnvironmental       0xA0530   /* Actor_AllocTask's default task +0x40 */

static const struct { uint32_t rva; uint8_t b[10]; const char *name; } s_sig[] = {
    { MON_RVA_Encounter_TickMonsterSpawnSlots,  {0x40,0x56,0x41,0x56,0x48,0x83,0xEC,0x68,0x33,0xF6}, "Encounter_TickMonsterSpawnSlots" },
    { MON_RVA_Monster_PickClosestVisibleTarget, {0x40,0x55,0x41,0x55,0x41,0x56,0x41,0x57,0x48,0x83}, "Monster_PickClosestVisibleTargetFromParty" },
    { MON_RVA_Actor_SpawnAtPos,                 {0x40,0x55,0x57,0x48,0x83,0xEC,0x58,0x48,0x89,0x74}, "Actor_SpawnAtPos" },
    { MON_RVA_Actor_AdvanceLevelByDays,         {0x66,0x44,0x89,0x44,0x24,0x18,0x48,0x89,0x4C,0x24}, "Actor_AdvanceLevelByDays" },
    { MON_RVA_Actor_SyncSceneNodeTransformAndAnim,{0x40,0x55,0x56,0x57,0x48,0x8D,0x6C,0x24,0xE0,0x48}, "Actor_SyncSceneNodeTransformAndAnim" },
    { MON_RVA_Actor_ApplyAnimArchiveToWidget,   {0x48,0x85,0xC9,0x0F,0x84,0x6B,0x03,0x00,0x00,0x55}, "Actor_ApplyAnimArchiveToWidget" },
    { MON_RVA_nsFileArchive_Load,               {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x6C,0x24,0x10}, "nsFileArchive_Load" },
    { MON_RVA_nsFileArchive_Release,            {0x40,0x53,0x57,0x41,0x56,0x48,0x83,0xEC,0x40,0x48}, "nsFileArchive_Release" },
    { MON_RVA_Task_MarkForDestruction,          {0x48,0x85,0xC9,0x0F,0x84,0xA5,0x00,0x00,0x00,0x53}, "Task_MarkForDestruction" },
    { MON_RVA_Actor_OnDefeatedCleanup,          {0x40,0x55,0x53,0x48,0x8D,0x6C,0x24,0xD8,0x48,0x81}, "Actor_OnDefeatedCleanup" },
    { MON_RVA_Actor_TickPendingDestroyCountdown,{0x0F,0xB7,0x41,0x36,0x66,0x85,0xC0,0x74,0x08,0x66}, "Actor_TickPendingDestroyCountdown" },
    { MON_RVA_Monster_TickExpandThenFadeAwayDeath,{0x40,0x53,0x48,0x83,0xEC,0x20,0x0F,0xB7,0x81,0x40}, "Monster_TickExpandThenFadeAwayDeath" },
    { MON_RVA_Combat_ResolveHit,                {0x48,0x89,0x5C,0x24,0x18,0x55,0x56,0x57,0x41,0x54}, "Combat_ResolveHit" },
    { MON_RVA_HitTask_Register,                 {0x4C,0x8B,0x05,0x71,0xB7,0xC5,0x00,0x4C,0x8B,0xD1}, "HitTask_RegisterChildTaskInChannels" },
    { MON_RVA_Action_TriggerAttacker,           {0x48,0x89,0x6C,0x24,0x10,0x48,0x89,0x74,0x24,0x20}, "Action_TriggerAttacker" },
    { MON_RVA_DamageNumber_Spawn,               {0x85,0xD2,0x0F,0x84,0x1A,0x03,0x00,0x00,0x53,0x55}, "DamageNumber_Spawn" },
    { MON_RVA_Player_CheckStatusFlag,           {0x40,0x53,0x48,0x83,0xEC,0x20,0x8B,0xDA,0x48,0x85}, "Player_CheckStatusFlag" },
    { MON_RVA_Sfx_PlayAtWorldPos,               {0x48,0x89,0x5C,0x24,0x10,0x48,0x89,0x6C,0x24,0x18}, "Sfx_PlayAtWorldPos" },
    { MON_RVA_Monster_DistanceToTarget,         {0x44,0x8B,0x01,0x4C,0x8B,0xCA,0x8B,0x02,0xC1,0xF8}, "Monster_DistanceToTarget" },
    { MON_RVA_Math_Atan2_Q12,                   {0x45,0x33,0xD2,0x85,0xC9,0x7E,0x5E,0x85,0xD2,0x7E}, "Math_Atan2_Q12" },
    { MON_RVA_Monster_PlaySpawnEntryFxAndSfx,   {0x40,0x53,0x48,0x81,0xEC,0xA0,0x00,0x00,0x00,0x48}, "Monster_PlaySpawnEntryFxAndSfx" },
    { MON_RVA_Actor_DestroyAndFreeResources,    {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x6C,0x24,0x10}, "Actor_DestroyAndFreeResources" },
};
/* v2 functions: a mismatch only disables the v2 feature that needs it (adoption, push, taming) */
static const struct { uint32_t rva; uint8_t b[10]; const char *name; } s_sig2[] = {
    { MON_RVA_Npc_FinalizeTeleportAndNotify,    {0x48,0x85,0xC9,0x0F,0x84,0xC8,0x0A,0x00,0x00,0x53}, "Npc_FinalizeTeleportAndNotify" },
    { MON_RVA_MonsterScript_SpawnTask,          {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x74,0x24,0x10}, "MonsterScript_SpawnTaskAndLoadScript" },
    { MON_RVA_MonsterScript_RunnerTick,         {0x48,0x89,0x5C,0x24,0x10,0x48,0x89,0x6C,0x24,0x18}, "MonsterScript_RunnerTick" },
    { MON_RVA_MonsterScript_ResetContextState,  {0x48,0x8B,0x01,0x45,0x33,0xC0,0x44,0x89,0x41,0x30}, "MonsterScript_ResetContextState" },
    { MON_RVA_Encounter_SpawnMonsterFromTemplate,{0x4C,0x8B,0xDC,0x57,0x41,0x57,0x48,0x83,0xEC,0x58}, "Encounter_SpawnMonsterFromTemplate" },
    { MON_RVA_Companion_TickAI,                 {0x40,0x53,0x56,0x41,0x55,0x48,0x81,0xEC,0xB0,0x00}, "Companion_TickAI" },
    { MON_RVA_Actor_PostTickEnvironmental,      {0x40,0x57,0x48,0x83,0xEC,0x40,0xF6,0x81,0x3C,0x02}, "Actor_PostTickEnvironmentalAndStatusDamage" },
};
static const struct { uint32_t rva; uint8_t b[10]; const char *name; } s_sigPush =
    { MON_RVA_Actor_CollideAndPushPairApart,    {0x48,0x89,0x5C,0x24,0x18,0x48,0x89,0x7C,0x24,0x20}, "Actor_CollideAndPushPairApart" };
static const struct { uint32_t rva; uint8_t b[10]; const char *name; } s_sigTame[] = {
    { MON_RVA_MonsterTame_Roll,                 {0x48,0x89,0x6C,0x24,0x10,0x48,0x89,0x74,0x24,0x18}, "MonsterTame_RollAttemptWithItem" },
    { MON_RVA_MonsterTame_Stash,                {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x74,0x24,0x10}, "MonsterTame_StashRollResultAndBeginReaction" },
    { MON_RVA_MonsterFarm_HandlePet,            {0x48,0x89,0x5C,0x24,0x18,0x57,0x48,0x83,0xEC,0x20}, "MonsterFarm_HandlePetInteractionAndRollStatBump" },
};

/* ---------------------------------------------------------------- struct offsets */
/* gate_mng work */
#define GM_GATE0        0x00
#define GM_KILL         0x10      /* 10 x Actor_t* */
#define GM_CURSOR       0x60      /* u8 */
#define GM_COUNT        0x61      /* u8 */
#define GM_SELECTOR     0x62      /* u16 */
#define GM_TASK         0x68      /* Task_t* */
/* gate behaviour work */
#define GW_ACTOR        0x00      /* the gate actor */
#define GW_PATTERN      0x08      /* u32 */
#define GW_ENTRY        0x0C      /* u32 */
#define GW_WAVE         0x38      /* 8 bytes: ai_state .. pad */
#define GW_SPAWN        0x40      /* 80 bytes: spawn-slot records */
#define GW_LIST         0x90      /* 10 x Actor_t* spawned by this gate */
#define GW_TAIL         0xE0      /* 5 bytes: quota target, engaged count, state flags, ramp, paralyzed */
#define GW_ENGAGED      0xE1      /* u8 */

/* hit volume / AttackInfo (448 bytes, docs_pvp.md 1.1) */
#define HV_SERIAL      0x04
#define HV_PRIO_TGT    0x89
#define HV_CHANNEL     0x8A
#define HV_TESTMASK    0x8B
#define HV_FLAGS       0x8C
#define HV_OWNER       0x90
#define HV_CB_ATTACKER 0x98
#define HV_CB_TARGET   0xA0
#define HV_X           0xB0
#define HV_Y           0xB2
#define HV_Z           0xB4
#define HV_OFS_X       0x150
#define HV_OFS_Y       0x152
#define AI_KB_X        0x130
#define AI_KB_SPEED    0x134
#define AI_LAUNCH      0x138
#define AI_LAUNCH_ADD  0x13C
#define AI_FLAGS       0x140
#define AI_BASE        0x144
#define AI_MULT        0x148
#define AI_KB_STRENGTH 0x14C
#define AI_HUNGER      0x14E
#define AI_PROC        0x154
#define AI_HP_DRAIN    0x162
#define VOL_BYTES      0x1C0

/* Actor_t (600 bytes) */
#define A_TASK         0x000
#define A_CHAR         0x008
#define A_FLAGS        0x010      /* status_equip_flags: 1 player, 4 monster, 0x100 projectile, 0x200 companion class,
                                     0x800 boss/chest class, 0x10000 defeat runs an event, 0x10000000 hidden */
#define A_NODE         0x018
#define A_MODEL        0x020
#define A_HITSTOP      0x030
#define A_CB_ANIM_END  0x048
#define A_Z            0x050
#define A_X            0x058
#define A_Y            0x05C
#define A_DEPTH        0x060
#define A_PREV         0x064      /* prev x, y, z: Actor_OnDefeatedCleanup drops items at prev x/y */
#define A_VEL          0x070
#define A_DRIFT        0x07C      /* x, y push accumulators (Actor_CollideAndPushPairApart) */
#define A_SCALE        0x088
#define A_FACING       0x09C
#define A_MODEL_YAW    0x0A2
#define A_BODY_VOL     0x0E8
#define A_ATTACK_VOL   0x0F0
#define A_HELD         0x108
#define A_LAST_VICTIM  0x118      /* +280, attacker side, written by Combat_ResolveHit */
#define A_LAST_ATTACKER 0x120     /* +288, defender side */
#define A_AI_CTX       0x128      /* +296 MonsterScriptCtx_t* (back pointer, ctx +0 = actor) */
#define A_STATS        0x130
#define A_ANIM_ORD     0x1CC
#define A_ANIM_ID      0x1D0
#define A_CONTROL      0x238      /* 0x20 untouchable, 0x40 skip range cull, 0x800000 running,
                                     0x20000000 outside the camera range, 0x40000000 dying/map changed */
#define A_MISC         0x23C      /* 0x4 culled this frame, 0x10000 damage boost */
#define ACTOR_BYTES    600
/* PlayerStats_t (608 bytes) */
#define S_HP           0
#define S_HP_MAX       8
#define S_CRIT         72
#define S_AI_SCRIPT    84         /* u32 AIBN script id, -1 = none (Actor_SpawnFromSpawnDescriptor's test) */
#define S_STATUS       172
#define S_SIGHT        220        /* u16, 0xFFFF = unlimited */
#define S_FOV          222        /* u16 full width */
#define S_DROP_ID      288        /* u32[4] */
#define S_ACCESSORY    408
#define S_LEVEL        440        /* u16 */
#define S_KILL_XP      444        /* u32 */
#define STATS_BYTES    608
/* AI ctx */
#define CTX_ACTOR      0x00
#define CTX_TARGET     0x08
#define CTX_LEADER     0x18
#define CTX_FLAGS      0x28
#define CTXF_WILD      0x8
/* Task_t */
#define T_FLAGS        0x20
#define T_POOL         0x18
#define T_TICK         0x38
#define T_POST_TICK    0x40
#define T_DESTROY      0x50
#define T_PARENT       0x58
#define T_FIRST_CHILD  0x60
#define T_CHILD_NEXT   0x70
#define T_WORK         0xB0
/* model */
#define N_FLAGS        0x008
#define M_RATE         384
#define M_TIME         392
#define M_FLAG_LOOP    0x4

#define CH_MONSTER_BODY 0x04      /* ch2: monster bodies (player/companion weapons test it) */
#define CH_PLAYER_BODY  0x01      /* ch0: player bodies (monster weapons test it) */
#define GSF_FADE_      0x8000000u
#define GSF_ARRIVING_  0x800000u
#define GSF_NOT_GAME   0x401000u
#define SE_ATTACK_01   0x1002279u /* "was hit" sound (as pvp.c) */
#define SE_DEFEAT      0x1002253u /* Actor_OnDefeatedCleanup's death sound */

#define AT(T, p, off) (*(T *)((uint8_t *)(p) + (off)))

typedef void    (__fastcall *GateTickFn)(void *work);
typedef void   *(__fastcall *PickFn)(void *ctx);
typedef void   *(__fastcall *SpawnAtPosFn)(void *parent, uint16_t chr, char mode, int x, int y);
typedef void    (__fastcall *ActorFn)(void *actor);
typedef void    (__fastcall *LevelFn)(void *actor, uint32_t levels);
typedef void    (__fastcall *ApplyAnimFn)(void *model, void *archive);
typedef void   *(__fastcall *LoadFn)(int index, int flags, int64_t a3, int64_t a4);
typedef void    (__fastcall *ReleaseFn)(int index, int a2);
typedef void    (__fastcall *DestroyFn)(void *actor, void *arg);
typedef int64_t (__fastcall *ResolveFn)(void *atk, void *target);
typedef void    (__fastcall *RegisterFn)(void *vol);
typedef int64_t (__fastcall *TriggerFn)(void *task, uint16_t kind, void *payload);
typedef void    (__fastcall *DmgNumFn)(void *actor, int value, int x, int y, char kind, char a6, uint8_t a7);
typedef uint32_t(__fastcall *CheckFlagFn)(void *actor, uint32_t mask);
typedef void   *(__fastcall *SfxFn)(uint32_t id, int x, int y, float vol);
typedef uint32_t(__fastcall *DistFn)(const int *a, const int *b);
typedef uint16_t(__fastcall *Atan2Fn)(int dx, int dy);
typedef void   *(__fastcall *ScriptSpawnFn)(void *args);
typedef void    (__fastcall *CtxFn)(void *ctx);
typedef uint8_t*(__fastcall *GateSpawnFn)(void *tpl, void *archive);
typedef int16_t (__fastcall *RollFn)(void *mon, void *item);
typedef char    (__fastcall *StashFn)(void *mon, uint16_t roll);
typedef char    (__fastcall *PetFn)(void *actor);

/* ---------------------------------------------------------------- tuning */
#define SEND_EVERY     2          /* authority ticks between state messages (30 Hz) */
#define GATES_EVERY    30         /* authority ticks between gate records */
#define PRESENCE_EVERY 15         /* ticks between presence messages */
#define PEER_FRESH     45         /* a peer's presence / a stream counts this many ticks */
#define INTERP_DELAY   6          /* mirrors render this many authority ticks behind the newest state */
#define RING           8          /* states kept per mirror */
#define SETTLE_TICKS   20         /* field-ok ticks after arriving before anything is decided */
#define ARRIVE_WAIT    60         /* after settling: ticks to wait for another player's stream */
#define SUCCESSION_GRACE 90       /* a mirror gives an expected successor this long to start streaming */
#define BLIP_TICKS     120        /* field not ok this long on the same room: role OFF */
#define AWAY_ON        60         /* paused ticks before this PC counts as away */
#define AWAY_OFF       120        /* unpaused ticks before it counts as back */
#define HANDOFF_HOLD   120        /* minimum authority ticks before handing off again (no ping-pong) */
#define MIRROR_STALE   120        /* authority ticks without a state for a mirror: remove it */
#define IN_TIMEOUT     90         /* ticks a queued hit / tame may wait */
#define KEEP_CLIPS     8
#define MAX_MIR        24         /* mirror entries (live + waiting for their destroy) */
#define OUT_Q          32
#define IN_Q           16
#define CULL_X         200        /* Actor_RecomputePerFrameVisibilityFlags window (world units) */
#define CULL_Y         120

enum { ROLE_OFF = 0, ROLE_AUTH, ROLE_MIRROR };

/* authority: one entry per id */
typedef struct {
    uint8_t *actor;            /* NULL = free; compared, only dereferenced while still in its game slot */
    uint8_t  gen;
    uint8_t  killSent;         /* KILL/DESPAWN already sent for this actor */
    uint8_t  lootZeroed;
    uint8_t  forcedNear;       /* we set control 0x40 (exempt from the camera-range freeze) */
    uint8_t  hadNearBit;       /* control 0x40 was already set by the game */
    uint8_t  killer;           /* player index of the last attacker, MON_NOBODY */
    int8_t   slot;             /* game slot: 0..9 kill list, 10/11 gate slot 0/1 */
    uint16_t chr;
    uint32_t spawnTick;
    int32_t  hp, x, y;         /* cached each tick (used after the actor is gone) */
} Trk;

/* mirror side */
typedef struct { uint32_t stamp; uint8_t have; MonState s; } RingEnt;
typedef struct {
    uint8_t  *actor;           /* NULL = free entry */
    int       id;              /* 0..11 */
    uint8_t   gen;
    uint8_t   released;        /* killed / removed: no more stream, our hooks stay until the destroy */
    uint8_t   inKill;          /* registered in the local kill list at slot killSlot */
    uint8_t   parked;          /* echo test only: a demoted monster nobody streams (waits for adoption) */
    uint8_t   origSaved;       /* the fields below hold the actor's own values */
    uint8_t   had40;           /* control 0x40 before we set it */
    uint8_t   bodyCh, bodyMask;/* body volume channel / test mask before we rewrote them */
    uint8_t   gateOf;          /* demoted monster: 1/2 = member of gate id 10/11 (streamed ones: MonState.gate) */
    int       killSlot;
    uint16_t  chr;
    uint32_t  epoch;
    DestroyFn origDestroy;
    void     *origPost;
    void     *bodyCb;
    uint8_t  *scriptTask;      /* demoted monster: its AI script task (tick parked) */
    uint8_t  *behTask;         /* demoted gate: its behaviour task (tick parked) */
    uint16_t  keep[KEEP_CLIPS];
    int       nkeep;
    uint32_t  lastStamp;       /* authority stamp of the newest state (0 = none yet) */
    uint32_t  born;            /* s_tick when the entry was made */
    uint32_t  ringPos;
    RingEnt   ring[RING];
    int       hidden, untouchable;
} Mir;

typedef struct { MonHit h; int from; uint32_t t; } InHit;
typedef struct { MonTame m; int from; uint32_t t; } InTame;
typedef struct { int len; uint8_t b[8 + sizeof(MonHit)]; int reliable; } OutMsg;
typedef struct { uint32_t rx; uint16_t room; uint8_t flags, stream; } Peer;
typedef struct { int valid; uint32_t epoch; MonGate g; } GateRec;

static int       s_ok, s_okAdopt, s_okPush, s_okTame;
static uint8_t   s_msgType;
static int       s_role = ROLE_OFF;
static uint16_t  s_room;
static uint32_t  s_settle;            /* field-ok ticks on the current room */
static uint32_t  s_blip;              /* consecutive not-field-ok ticks on the same room */
static uint16_t  s_stashSel;          /* a withheld gate_mng spawn request (room id) */
static int       s_killerOnly;
static int       s_echo;
static int32_t   s_echoDx;
static uint32_t  s_tick;

/* roles (v2) */
static uint32_t  s_epoch;             /* AUTH: my stream's epoch */
static uint32_t  s_mirEpoch;          /* MIRROR: the epoch my mirrors belong to */
static uint32_t  s_roleSince;         /* s_tick of the last role change */
static int       s_spawned;           /* AUTH: gates placed on this visit (MPF_SPAWNED) */
static int       s_yieldTo = -1;      /* AUTH: a lower player streams this room too */
static uint32_t  s_pausedTicks, s_unpausedTicks;
static int       s_away;
static uint8_t   s_lastPresFlags = 0xFF;
static Peer      s_peers[MON_PLAYERS];
static uint32_t  s_echoAdoptAt;       /* echo Ctrl+F8: adopt the parked monsters at this tick */
static int       s_echoKeys;

static Trk       s_trk[MON_IDS];
static Mir       s_mir[MAX_MIR];
static struct { uint8_t gen, valid; } s_deadGen[MON_IDS];   /* mirror side: killed ids (late states ignored) */
static int       s_streamFrom = -1;   /* player index whose states we mirror */
static uint32_t  s_newest;            /* newest authority stamp */
static double    s_play;
static int       s_playValid;
static uint32_t  s_lastRx;            /* s_tick of the last state message from s_streamFrom */
static GateRec   s_gateRec[2];        /* newest gate records (ids 10/11) */

static OutMsg    s_out[OUT_Q];  static int s_outHead, s_outN;
static InHit     s_inHit[IN_Q]; static int s_inHitHead, s_inHitN;    /* authority: players' hits */
static InHit     s_inAtk[IN_Q]; static int s_inAtkHead, s_inAtkN;    /* victim: monster attacks */
static InTame    s_inTame[IN_Q]; static int s_inTameN;               /* authority: tame attempts */
static MonTameResult s_tameOk[4]; static int s_tameOkN;              /* giver: successful tames to finish */

static uint8_t  *s_pup[PUPPET_MAX_PEERS + 1];      /* puppet bodies seen last tick (by puppet slot) */
static int32_t   s_pupX[PUPPET_MAX_PEERS + 1], s_pupY[PUPPET_MAX_PEERS + 1];
static uint8_t   s_pupMoving[PUPPET_MAX_PEERS + 1];
static __declspec(align(16)) uint8_t s_hurt[PUPPET_MAX_PEERS + 1][VOL_BYTES];   /* puppets' ch0 hurt volumes */
static uint8_t  *s_hurtOf[PUPPET_MAX_PEERS + 1];   /* puppet the volume was built for */
static __declspec(align(16)) uint8_t s_atk[VOL_BYTES];
static __declspec(align(16)) uint8_t s_acc[272];
static uint32_t  s_serial = 0x4D4F4E00;

/* ---------------------------------------------------------------- small helpers */
/* g_playerActor is an inline Actor_t*[3] at +0xE15078 (not a pointer to an array) */
static uint8_t *party(int i)      { return (i >= 0 && i < 3) ? ((uint8_t **)RF4(MON_RVA_g_playerActor))[i] : NULL; }
static uint32_t gsf(void)         { return RF4V(uint32_t, MON_RVA_g_globalGameStateFlags); }
static uint16_t room_id(void)     { return RF4V(uint16_t, MON_RVA_g_currentRoomId); }
static uint8_t *gate_mng(void)    { return RF4V(uint8_t *, MON_RVA_g_activeKillAggregateList); }
static int maze_room(uint16_t r)  { return (uint16_t)(r - 442) <= 11; }
static int field_ok(void)
{
    return mp_world_ready() && party(0) && RF4V(void *, MON_RVA_g_currentMapTask) && gate_mng()
        && !(gsf() & (GSF_ARRIVING_ | GSF_NOT_GAME | GSF_FADE_));
}
static void *tick_of(const uint8_t *a)
{
    uint8_t *task = a ? AT(uint8_t *, a, A_TASK) : NULL;
    return task ? AT(void *, task, T_TICK) : NULL;
}
static int task_dying(const uint8_t *a)
{
    uint8_t *task = a ? AT(uint8_t *, a, A_TASK) : NULL;
    return !task || (AT(uint32_t, task, T_FLAGS) & 0x100);
}
static int actor_gone(const uint8_t *a)   /* marked for destruction or fading out */
{
    void *t = tick_of(a);
    return task_dying(a) || t == RF4(MON_RVA_Actor_TickPendingDestroyCountdown)
        || t == RF4(MON_RVA_Monster_TickExpandThenFadeAwayDeath);
}
static int actor_paused(const uint8_t *a)
{
    uint8_t *task = a ? AT(uint8_t *, a, A_TASK) : NULL, *pool = task ? AT(uint8_t *, task, T_POOL) : NULL;
    return !pool || AT(uint32_t, pool, 112) || AT(uint32_t, pool, 116);
}
static int32_t hp_of(const uint8_t *a)
{
    uint8_t *s = AT(uint8_t *, a, A_STATS);
    return s ? AT(int32_t, s, S_HP) : 0;
}
static uint8_t *resolve_owner(uint8_t *a, int *projectile)   /* as Combat_ResolveHit (docs_pvp.md 2.1) */
{
    int i;
    *projectile = 0;
    for (i = 0; i < 2 && a && (AT(uint32_t, a, A_FLAGS) & 0x100); i++) {
        uint8_t *task = AT(uint8_t *, a, A_TASK), *parent = task ? AT(uint8_t *, task, T_PARENT) : NULL;
        *projectile = 1;
        a = parent ? AT(uint8_t *, parent, T_WORK) : NULL;
    }
    return a;
}
static uint32_t dist_units(uint8_t *a, uint8_t *b)
{
    return ((DistFn)RF4(MON_RVA_Monster_DistanceToTarget))((const int *)(a + A_X), (const int *)(b + A_X));
}
/* the child task of `parent` whose tick is `tick` (tick NULL: whose work is `work`) */
static uint8_t *child_task(uint8_t *parent, void *tick, void *work)
{
    uint8_t *c = parent ? AT(uint8_t *, parent, T_FIRST_CHILD) : NULL, *first = c;
    int n;
    for (n = 0; c && n < 64; n++) {
        if (tick ? AT(void *, c, T_TICK) == tick : AT(void *, c, T_WORK) == work) return c;
        c = AT(uint8_t *, c, T_CHILD_NEXT);
        if (c == first) break;
    }
    return NULL;
}
/* puppet slot <-> player index (the same rule as mp.c's puppet_slot / player_of_slot) */
static int me_player(void)               { return s_echo ? 0 : mp_player_index(); }
static int slot_of_player(int p)         { int me = me_player(); return (p == 0 && me != 0) ? me : p; }
static int player_of_slot(int s)         { int me = me_player(); return (me != 0 && s == me) ? 0 : s; }

/* ---------------------------------------------------------------- messages */

static void out_push(const void *msg, int len, int reliable)
{
    OutMsg *o;
    if (len > (int)sizeof s_out[0].b) return;
    if (s_outN == OUT_Q) { s_outHead = (s_outHead + 1) % OUT_Q; s_outN--; }
    o = &s_out[(s_outHead + s_outN) % OUT_Q];
    memcpy(o->b, msg, len);
    o->len = len;
    o->reliable = reliable;
    s_outN++;
}

static void fill_hdr_room(MonMsgHdr *h, uint8_t kind, int to, int from, uint16_t room)
{
    h->type = s_msgType;
    h->kind = kind;
    h->from = (uint8_t)from;
    h->to = (uint8_t)to;
    h->room = room;
    h->count = 0;
    h->version = MON_VER;
}
static void fill_hdr(MonMsgHdr *h, uint8_t kind, int to, int from) { fill_hdr_room(h, kind, to, from, room_id()); }

static void handle(int from_player, const uint8_t *msg, int len, int echoSide);

/* queue (from inside the hit system) or send now; echo mode loops it back */
static void send_msg(const void *msg, int len, int reliable, int queue)
{
    if (s_echo) { handle(-1, (const uint8_t *)msg, len, 1); return; }
    if (queue) out_push(msg, len, reliable);
    else mp_monster_send(reliable, msg, len);
}

static void send_event_raw(int id, uint8_t gen, uint16_t chr, int killer, int32_t x, int32_t y, uint8_t kind)
{
    uint8_t buf[sizeof(MonMsgHdr) + sizeof(MonEvent)];
    MonEvent *e = (MonEvent *)(buf + sizeof(MonMsgHdr));
    fill_hdr((MonMsgHdr *)buf, MK_EVENT, MON_NOBODY, me_player());
    memset(e, 0, sizeof *e);
    e->id = (uint8_t)id;
    e->gen = gen;
    e->kind = kind;
    e->killer = (uint8_t)killer;
    e->char_id = chr;
    e->x = x;
    e->y = y;
    send_msg(buf, sizeof buf, 1, 0);
    mp_log("monsters: %s id %d gen %u (char %u, killer %d)", kind == ME_KILL ? "KILL" : "DESPAWN",
           id, gen, chr, killer == MON_NOBODY ? -1 : killer);
}
static void send_event(int id, const Trk *t, uint8_t kind)
{
    send_event_raw(id, t->gen, t->chr, t->killer, t->x, t->y, kind);
}

static void send_result(int to, const MonHit *h, uint8_t flags, int damage, int queue)
{
    uint8_t buf[sizeof(MonMsgHdr) + sizeof(MonResult)];
    MonResult *r = (MonResult *)(buf + sizeof(MonMsgHdr));
    fill_hdr((MonMsgHdr *)buf, MK_RESULT, to, me_player());
    memset(r, 0, sizeof *r);
    r->id = h->id;
    r->gen = h->gen;
    r->flags = flags;
    r->damage = damage;
    r->serial = h->serial;
    send_msg(buf, sizeof buf, 1, queue);
}

/* the AttackInfo `a` -> MonHit (shared by both directions) */
static void hit_from_volume(MonHit *h, uint8_t *a, uint8_t *owner, int proj)
{
    uint8_t *stats = owner ? AT(uint8_t *, owner, A_STATS) : NULL;
    int i;
    memset(h, 0, sizeof *h);
    h->version = MON_VER;
    h->flags = (uint8_t)((proj ? MHF_PROJECTILE : 0) | (owner && (AT(uint32_t, owner, A_MISC) & 0x10000) ? MHF_OWNER_BOOST : 0));
    if (stats && !proj) { int32_t c = AT(int32_t, stats, S_CRIT); h->crit_q12 = (uint16_t)(c < 0 ? 0 : c > 0xFFFF ? 0xFFFF : c); }
    if (owner) { h->att_x = AT(int32_t, owner, A_X); h->att_y = AT(int32_t, owner, A_Y); }
    h->anchor_x = AT(int16_t, a, HV_X);
    h->anchor_y = AT(int16_t, a, HV_Y);
    h->atk_flags = AT(uint32_t, a, AI_FLAGS);
    h->base_atk = AT(int32_t, a, AI_BASE);
    /* replayed as a non-projectile on the other PC: undo the melee-only fire boost (docs_pvp.md 3) */
    if (proj && (h->atk_flags & 1)) h->base_atk = (int32_t)(((int64_t)h->base_atk * 4096 + 2176) / 4352);
    h->mult_q12 = AT(int32_t, a, AI_MULT);
    h->kb_x = AT(int32_t, a, AI_KB_X);
    h->kb_speed = AT(int32_t, a, AI_KB_SPEED);
    h->launch = AT(int32_t, a, AI_LAUNCH);
    h->launch_add = AT(int32_t, a, AI_LAUNCH_ADD);
    h->kb_strength = AT(int16_t, a, AI_KB_STRENGTH);
    h->hunger = AT(uint16_t, a, AI_HUNGER);
    for (i = 0; i < 7; i++) h->proc[i] = AT(uint16_t, a, AI_PROC + 2 * i);
    h->hp_drain = AT(uint16_t, a, AI_HP_DRAIN);
    h->serial = AT(uint32_t, a, HV_SERIAL);
}

/* MonHit -> s_atk (an AttackInfo as Attack_PopulateAttackInfoFromWeaponAndStatus leaves it) */
static void volume_from_hit(const MonHit *h, uint8_t *owner)
{
    int i;
    memset(s_atk, 0, sizeof s_atk);
    AT(uint16_t, s_atk, 0) = 1;
    AT(uint32_t, s_atk, HV_SERIAL) = ++s_serial;
    memset(s_atk + 8, 0xFF, 0x80);
    AT(uint32_t, s_atk, HV_FLAGS) = 0x201;
    AT(uint8_t *, s_atk, HV_OWNER) = owner;
    AT(void *, s_atk, HV_CB_ATTACKER) = RF4(MON_RVA_Combat_ResolveHit);
    AT(int16_t, s_atk, HV_X) = h->anchor_x;
    AT(int16_t, s_atk, HV_Y) = h->anchor_y;
    AT(int32_t, s_atk, AI_KB_X) = h->kb_x;
    AT(int32_t, s_atk, AI_KB_SPEED) = h->kb_speed;
    AT(int32_t, s_atk, AI_LAUNCH) = h->launch;
    AT(int32_t, s_atk, AI_LAUNCH_ADD) = h->launch_add;
    AT(uint32_t, s_atk, AI_FLAGS) = h->atk_flags;
    AT(int32_t, s_atk, AI_BASE) = h->base_atk;
    AT(int32_t, s_atk, AI_MULT) = h->mult_q12;
    AT(int16_t, s_atk, AI_KB_STRENGTH) = h->kb_strength;
    AT(uint16_t, s_atk, AI_HUNGER) = h->hunger;
    for (i = 0; i < 7; i++) AT(uint16_t, s_atk, AI_PROC + 2 * i) = h->proc[i];
    AT(uint16_t, s_atk, AI_HP_DRAIN) = h->hp_drain;
}

/* hit-stop on the attacking actor, spark + flash at the anchor midpoint, sound (what pvp.c does) */
static void hit_feedback(uint8_t *src, uint8_t *a, uint8_t *b, uint8_t *victim)
{
    int payload[28];
    if (src) { AT(uint16_t, src, A_HITSTOP) = 5; AT(uint16_t, src, A_HITSTOP + 2) = 5; }
    memset(payload, 0, sizeof payload);
    payload[0] = ((AT(int16_t, a, HV_X) + AT(int16_t, b, HV_X)) << 11) & 0xFFFFF000;
    payload[1] = ((AT(int16_t, a, HV_Y) + AT(int16_t, b, HV_Y)) << 11) & 0xFFFFF000;
    payload[17] = (int)(AT(uint32_t, a, AI_FLAGS) & 0x7F);
    if (victim && AT(void *, victim, A_TASK)) {
        ((TriggerFn)RF4(MON_RVA_Action_TriggerAttacker))(AT(void *, victim, A_TASK), 2, payload);
        ((TriggerFn)RF4(MON_RVA_Action_TriggerAttacker))(AT(void *, victim, A_TASK), 3, payload);
    }
    if (victim) ((SfxFn)RF4(MON_RVA_Sfx_PlayAtWorldPos))(SE_ATTACK_01, AT(int32_t, victim, A_X), AT(int32_t, victim, A_Y), 1.0f);
}

/* put a volume into this frame's HitTask pool (never twice: docs_pvp.md 2.1) */
static void register_volume(uint8_t *vol)
{
    uint8_t *hs = RF4V(uint8_t *, MON_RVA_g_hitTaskScratchState);
    uint16_t n;
    int i;
    if (!hs) return;
    n = AT(uint16_t, hs, 0x30);
    for (i = 0; i < n; i++) if (AT(uint8_t **, hs, 0)[i] == vol) return;
    ((RegisterFn)RF4(MON_RVA_HitTask_Register))(vol);
}

/* ================================================================ authority side */

/* the actor in game slot s (0..9 kill list, 10/11 gate slot 0/1) */
static uint8_t *slot_actor(uint8_t *gm, int s)
{
    uint8_t *w;
    if (!gm || s < 0 || s > 11) return NULL;
    if (s < 10) return AT(uint8_t *, gm, GM_KILL + 8 * s);
    w = AT(uint8_t *, gm, GM_GATE0 + 8 * (s - 10));
    return w ? AT(uint8_t *, w, GW_ACTOR) : NULL;
}

static int trk_id_of(const uint8_t *a)      /* live (not yet reported) tracked actor */
{
    int i;
    if (!a) return -1;
    for (i = 0; i < MON_IDS; i++) if (s_trk[i].actor == a && !s_trk[i].killSent) return i;
    return -1;
}
static int trk_any_of(const uint8_t *a)
{
    int i;
    if (!a) return -1;
    for (i = 0; i < MON_IDS; i++) if (s_trk[i].actor == a) return i;
    return -1;
}
/* a free id for an actor in game slot s: the slot's own id if free, else any free id of its range */
static int trk_alloc(int s)
{
    int lo = s < 10 ? 0 : MON_GATE_ID0, hi = s < 10 ? 10 : MON_IDS, i;
    if (s >= 0 && s < MON_IDS && !s_trk[s].actor) return s;
    for (i = lo; i < hi; i++) if (!s_trk[i].actor) return i;
    return -1;
}

static int gate_member(uint8_t *gm, const uint8_t *a)
{
    int g, j;
    for (g = 0; g < 2; g++) {
        uint8_t *w = AT(uint8_t *, gm, GM_GATE0 + 8 * g);
        if (!w) continue;
        for (j = 0; j < 10; j++) if (AT(uint8_t *, w, GW_LIST + 8 * j) == a) return 1;
    }
    return 0;
}

static int share_filter(const uint8_t *a)
{
    uint32_t c = AT(uint32_t, a, A_CHAR), f = AT(uint32_t, a, A_FLAGS);
    if (!AT(void *, a, A_STATS) || !AT(void *, a, A_TASK)) return 0;
    if (f & (0x800 | 0x10000 | 0x200 | 1)) return 0;    /* boss/chest class, event defeat, companion, player */
    if (c >= 141 && c <= 143) return 0;                 /* chests / dropped-item actors */
    return (c >= 48 && c <= 253) || (c >= 359 && c < 392);
}

static int killer_of(const uint8_t *a)
{
    uint8_t *la = AT(uint8_t *, a, A_LAST_ATTACKER);
    int i;
    if (!la) return MON_NOBODY;
    for (i = 0; i < 3; i++) if (la == party(i)) return me_player();
    for (i = 1; i <= PUPPET_MAX_PEERS; i++) if (s_pup[i] && la == s_pup[i]) return player_of_slot(i);
    return MON_NOBODY;
}

static void trk_drop(int id, int sendEvent)
{
    Trk *t = &s_trk[id];
    if (t->actor && !t->killSent && sendEvent) send_event(id, t, t->hp <= 0 ? ME_KILL : ME_DESPAWN);
    t->actor = NULL;
    t->killSent = 0;
}

/* start tracking `a` (in game slot s) as id; gen 0 = next generation of that id */
static void trk_begin(int id, uint8_t *a, int s, uint8_t gen)
{
    Trk *t = &s_trk[id];
    uint8_t g = gen ? gen : (uint8_t)(t->gen + 1);
    memset(t, 0, sizeof *t);
    t->actor = a;
    t->gen = g ? g : 1;
    t->slot = (int8_t)s;
    t->chr = (uint16_t)AT(uint32_t, a, A_CHAR);
    t->spawnTick = s_tick;
    t->killer = MON_NOBODY;
    t->hp = hp_of(a);
    t->x = AT(int32_t, a, A_X);
    t->y = AT(int32_t, a, A_Y);
}

static Mir *mir_by_actor(const uint8_t *a);

/* this tick's view of one tracked id */
static void trk_tick(int id)
{
    Trk *t = &s_trk[id];
    if (!t->actor || t->killSent) return;
    if (actor_gone(t->actor)) {                         /* defeat cleanup ran (or the game removed it) */
        send_event(id, t, t->hp <= 0 ? ME_KILL : ME_DESPAWN);
        t->killSent = 1;
        return;
    }
    t->hp = hp_of(t->actor);
    t->x = AT(int32_t, t->actor, A_X);
    t->y = AT(int32_t, t->actor, A_Y);
    {
        int k = killer_of(t->actor);
        if (k != MON_NOBODY) t->killer = (uint8_t)k;
    }
    /* killer-only loot: a remote player's kill gives this PC no XP and no drops (cleanup runs later,
     * after the death knockback, and reads these fields) */
    if (s_killerOnly && t->hp <= 0 && !t->lootZeroed && t->killer != MON_NOBODY && t->killer != me_player()) {
        uint8_t *st = AT(uint8_t *, t->actor, A_STATS);
        AT(uint32_t, st, S_KILL_XP) = 0;
        memset(st + S_DROP_ID, 0, 16);
        t->lootZeroed = 1;
    }
}

static void trk_update(void)
{
    uint8_t *gm = gate_mng();
    int i, s;
    if (!gm) return;
    /* an actor that left its slot was reaped */
    for (i = 0; i < MON_IDS; i++)
        if (s_trk[i].actor && slot_actor(gm, s_trk[i].slot) != s_trk[i].actor) trk_drop(i, 1);
    /* new actors: gates, and kill-list monsters that a live gate spawned */
    for (s = 0; s < 12; s++) {
        uint8_t *a = slot_actor(gm, s);
        int id;
        if (!a || trk_any_of(a) >= 0 || mir_by_actor(a)) continue;
        if (actor_gone(a) || !share_filter(a) || (s < 10 && !gate_member(gm, a))) continue;
        if ((id = trk_alloc(s)) >= 0) trk_begin(id, a, s, 0);
    }
    for (i = 0; i < MON_IDS; i++) trk_tick(i);
}

/* is the tracked actor of id still in its game slot (then the game keeps it allocated) */
static int trk_in_slot(int id)
{
    const Trk *t = &s_trk[id];
    return t->actor && room_id() == s_room && slot_actor(gate_mng(), t->slot) == t->actor;
}

/* forget every tracked actor. Actors are only touched when they are provably still alive (still in
 * their gate_mng slot on the same room): killActors = destroy them silently, and undo our control 0x40. */
static void trk_clear_all(int killActors)
{
    int i;
    for (i = 0; i < MON_IDS; i++) {
        Trk *t = &s_trk[i];
        if (t->actor && !t->killSent && trk_in_slot(i)) {
            if (t->forcedNear && !t->hadNearBit) AT(uint32_t, t->actor, A_CONTROL) &= ~0x40u;
            if (killActors && !actor_gone(t->actor)) ((ActorFn)RF4(MON_RVA_Task_MarkForDestruction))(t->actor);
        }
        t->actor = NULL;
        t->killSent = 0;
    }
}

/* monsters near a remote player must not freeze or be auto-destroyed when they are outside THIS PC's
 * camera range: Actor_RecomputePerFrameVisibilityFlags sets control 0x20000000 unless 0x40 is set, and
 * Actor_PreTickFrameCleanupAndDecay destroys an actor with 0x20000000, its +56 timer at 0 and no 0x200 */
static void trk_near_puppets(void)
{
    int i, k;
    for (i = 0; i < MON_IDS; i++) {
        Trk *t = &s_trk[i];
        int isNear = 0;
        if (!t->actor || t->killSent) continue;
        for (k = 1; k <= PUPPET_MAX_PEERS && !isNear; k++) {
            int32_t dx, dy;
            if (!s_pup[k]) continue;
            dx = (AT(int32_t, t->actor, A_X) - AT(int32_t, s_pup[k], A_X)) >> 12;
            dy = (AT(int32_t, t->actor, A_Y) - AT(int32_t, s_pup[k], A_Y)) >> 12;
            isNear = dx > -CULL_X && dx < CULL_X && dy > -CULL_Y && dy < CULL_Y;
        }
        if (isNear && !t->forcedNear) {
            t->hadNearBit = (AT(uint32_t, t->actor, A_CONTROL) & 0x40) != 0;
            AT(uint32_t, t->actor, A_CONTROL) |= 0x40;
            t->forcedNear = 1;
        } else if (!isNear && t->forcedNear) {
            if (!t->hadNearBit) AT(uint32_t, t->actor, A_CONTROL) &= ~0x40u;
            t->forcedNear = 0;
        }
        /* with 0x40 set the pre-tick also skips its u16 timer at +56: run that decrement here */
        if (t->forcedNear && !t->hadNearBit && AT(uint16_t, t->actor, 0x38)) AT(uint16_t, t->actor, 0x38)--;
    }
}

/* the gate id (10/11) whose behaviour work lists `a`, or -1 */
static int gate_id_of_member(uint8_t *gm, const uint8_t *a)
{
    int g, j, i;
    for (g = 0; g < 2; g++) {
        uint8_t *w = AT(uint8_t *, gm, GM_GATE0 + 8 * g);
        if (!w) continue;
        for (j = 0; j < 10; j++) {
            if (AT(uint8_t *, w, GW_LIST + 8 * j) != a) continue;
            for (i = MON_GATE_ID0; i < MON_IDS; i++)
                if (s_trk[i].actor && !s_trk[i].killSent && s_trk[i].slot == 10 + g) return i;
            return -1;
        }
    }
    return -1;
}

static void capture_and_send(int reliable)
{
    uint8_t buf[sizeof(MonMsgHdr) + 8 + MON_IDS * sizeof(MonState)];
    MonMsgHdr *h = (MonMsgHdr *)buf;
    MonState *st = (MonState *)(buf + sizeof(MonMsgHdr) + 8);
    uint8_t *gm = gate_mng();
    int i, n = 0;
    fill_hdr(h, MK_STATES, MON_NOBODY, me_player());
    *(uint32_t *)(buf + sizeof(MonMsgHdr)) = s_tick;
    *(uint32_t *)(buf + sizeof(MonMsgHdr) + 4) = s_epoch;
    for (i = 0; i < MON_IDS; i++) {
        Trk *t = &s_trk[i];
        uint8_t *a = t->actor, *stats, *node, *model;
        MonState *o;
        int32_t sc;
        if (!a || t->killSent) continue;
        stats = AT(uint8_t *, a, A_STATS);
        node = AT(uint8_t *, a, A_NODE);
        model = AT(uint8_t *, a, A_MODEL);
        o = &st[n++];
        memset(o, 0, sizeof *o);
        o->id = (uint8_t)i;
        o->gen = t->gen;
        o->char_id = t->chr;
        o->level = stats ? AT(uint16_t, stats, S_LEVEL) : 1;
        if (i >= MON_GATE_ID0) o->flags |= MSF_GATE;
        else if (gm) { int g = gate_id_of_member(gm, a); o->gate = (uint8_t)(g >= 0 ? g - MON_GATE_ID0 + 1 : 0); }
        if (node && (AT(uint32_t, node, N_FLAGS) & 1)) o->flags |= MSF_HIDDEN;
        if (stats && AT(int32_t, stats, S_HP) <= 0) o->flags |= MSF_DYING;
        if (AT(uint32_t, a, A_CONTROL) & 0x20) o->flags |= MSF_UNTOUCHABLE;
        if (s_tick - t->spawnTick < 30) o->flags |= MSF_FRESH;
        o->x = AT(int32_t, a, A_X);
        o->y = AT(int32_t, a, A_Y);
        o->z = AT(int32_t, a, A_Z);
        o->facing = AT(uint16_t, a, A_FACING);
        o->model_yaw = AT(uint16_t, a, A_MODEL_YAW);
        o->anim = (uint16_t)AT(uint32_t, a, A_ANIM_ID);
        o->anim_ord = (uint16_t)AT(uint32_t, a, A_ANIM_ORD);
        if (model) {
            float r = AT(float, model, M_RATE) * 256.0f;
            if (AT(uint32_t, model, N_FLAGS) & M_FLAG_LOOP) o->flags |= MSF_LOOP;
            o->anim_time = AT(float, model, M_TIME);
            o->rate_q8 = (int16_t)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
        }
        sc = AT(int32_t, a, A_SCALE);
        o->scale = (uint16_t)(sc < 0 ? 0 : sc > 0xFFFF ? 0xFFFF : sc);
        if (stats) {
            o->hp = AT(int32_t, stats, S_HP);
            o->hp_max = AT(int32_t, stats, S_HP_MAX);
            o->status = AT(uint32_t, stats, S_STATUS);
        }
    }
    h->count = (uint8_t)n;
    send_msg(buf, (int)(sizeof(MonMsgHdr) + 8 + n * sizeof(MonState)), reliable, 0);
}

/* gate records: what an adopter needs to rebuild each tracked gate */
static void capture_gates(int reliable)
{
    uint8_t buf[sizeof(MonMsgHdr) + 4 + 2 * sizeof(MonGate)];
    MonMsgHdr *h = (MonMsgHdr *)buf;
    MonGate *g = (MonGate *)(buf + sizeof(MonMsgHdr) + 4);
    uint8_t *gm = gate_mng();
    int i, n = 0;
    if (!gm) return;
    fill_hdr(h, MK_GATES, MON_NOBODY, me_player());
    *(uint32_t *)(buf + sizeof(MonMsgHdr)) = s_epoch;
    for (i = MON_GATE_ID0; i < MON_IDS; i++) {
        Trk *t = &s_trk[i];
        uint8_t *w, *a = t->actor, *st, *node;
        MonGate *o;
        if (!a || t->killSent || t->slot < 10) continue;
        w = AT(uint8_t *, gm, GM_GATE0 + 8 * (t->slot - 10));
        if (!w || AT(uint8_t *, w, GW_ACTOR) != a) continue;
        st = AT(uint8_t *, a, A_STATS);
        node = AT(uint8_t *, a, A_NODE);
        o = &g[n++];
        memset(o, 0, sizeof *o);
        o->id = (uint8_t)i;
        o->gen = t->gen;
        o->char_id = t->chr;
        o->pattern = (uint16_t)AT(uint32_t, w, GW_PATTERN);
        o->entry = (uint16_t)AT(uint32_t, w, GW_ENTRY);
        o->x = (uint16_t)(AT(int32_t, a, A_X) >> 12);
        o->y = (uint16_t)(AT(int32_t, a, A_Y) >> 12);
        o->level = st ? AT(uint16_t, st, S_LEVEL) : 1;
        o->ctrl = (uint8_t)(AT(uint32_t, a, A_CONTROL) & 0x24);
        o->hidden = (uint8_t)(node && (AT(uint32_t, node, N_FLAGS) & 1));
        o->hp = st ? AT(int32_t, st, S_HP) : 0;
        o->hp_max = st ? AT(int32_t, st, S_HP_MAX) : 0;
        memcpy(o->wave, w + GW_WAVE, 8);
        memcpy(o->tail, w + GW_TAIL, 5);
        memcpy(o->spawn, w + GW_SPAWN, 80);
    }
    h->count = (uint8_t)n;
    send_msg(buf, (int)(sizeof(MonMsgHdr) + 4 + n * sizeof(MonGate)), reliable, 0);
}

static void send_presence_room(uint16_t room, uint8_t flags)
{
    uint8_t buf[sizeof(MonMsgHdr) + sizeof(MonPresence)];
    MonPresence *p = (MonPresence *)(buf + sizeof(MonMsgHdr));
    if (s_echo) return;
    fill_hdr_room((MonMsgHdr *)buf, MK_PRESENCE, MON_NOBODY, me_player(), room);
    memset(p, 0, sizeof *p);
    p->flags = flags;
    p->stream = (uint8_t)(s_role == ROLE_AUTH ? me_player() : s_role == ROLE_MIRROR && s_streamFrom >= 0 ? s_streamFrom : 0xFF);
    mp_monster_send(0, buf, sizeof buf);
}

static uint8_t presence_flags(void)
{
    uint8_t f = 0;
    if (party(0) && actor_paused(party(0))) f |= MPF_PAUSED;
    if (s_away) f |= MPF_AWAY;
    if (s_role == ROLE_AUTH) f |= MPF_AUTH;
    if (s_role == ROLE_AUTH && s_spawned) f |= MPF_SPAWNED;
    return f;
}

/* puppets seen this tick; scrub every pointer a tracked monster or a mirror keeps to a body that went
 * away (puppet bodies are killed with task flag 0x100 and freed in this frame's destroy phase, without
 * the pending-destroy countdown that makes the game's own references let go) */
static void scrub_actor(uint8_t *a, uint8_t *old)
{
    uint8_t *ctx;
    if (AT(uint8_t *, a, A_LAST_ATTACKER) == old) AT(uint8_t *, a, A_LAST_ATTACKER) = NULL;
    if (AT(uint8_t *, a, A_LAST_VICTIM) == old) AT(uint8_t *, a, A_LAST_VICTIM) = NULL;
    if (AT(uint8_t *, a, A_HELD) == old) AT(uint8_t *, a, A_HELD) = NULL;
    ctx = AT(uint8_t *, a, A_AI_CTX);
    if (ctx && AT(uint8_t *, ctx, CTX_ACTOR) == a && AT(uint8_t *, ctx, CTX_TARGET) == old)
        AT(uint8_t *, ctx, CTX_TARGET) = NULL;
}
static void puppets_update(void)
{
    int i, k;
    for (i = 1; i <= PUPPET_MAX_PEERS; i++) {
        uint8_t *now = (uint8_t *)puppet_actor(i), *old = s_pup[i];
        if (old && old != now) {
            for (k = 0; k < MON_IDS; k++)
                if (s_trk[k].actor && !s_trk[k].killSent) scrub_actor(s_trk[k].actor, old);
            for (k = 0; k < MAX_MIR; k++)
                if (s_mir[k].actor && !s_mir[k].released && !actor_gone(s_mir[k].actor)) scrub_actor(s_mir[k].actor, old);
            s_hurtOf[i] = NULL;
        }
        s_pupMoving[i] = (uint8_t)(now && (AT(int32_t, now, A_X) != s_pupX[i] || AT(int32_t, now, A_Y) != s_pupY[i]));
        if (now) { s_pupX[i] = AT(int32_t, now, A_X); s_pupY[i] = AT(int32_t, now, A_Y); }
        s_pup[i] = now;
    }
}

/* the remote players' puppets get a ch0 hurt volume (only monster weapons/spells and bodies test ch0
 * against it; the pair callback forwards tracked monsters' AttackInfos and runs their body push) */
static void register_hurt_volumes(void)
{
    int i;
    for (i = 1; i <= PUPPET_MAX_PEERS; i++) {
        uint8_t *p = s_pup[i], *v = s_hurt[i], *body, *node;
        if (!p || task_dying(p)) continue;
        node = AT(uint8_t *, p, A_NODE);
        if (node && (AT(uint32_t, node, N_FLAGS) & 1)) continue;     /* hidden here (scene, sender hidden) */
        body = AT(uint8_t *, p, A_BODY_VOL);
        if (!body) continue;
        if (s_hurtOf[i] != p) {                                       /* (re)build from the body's shape once */
            memcpy(v, body, VOL_BYTES);
            AT(uint16_t, v, 0) &= 0x7FF;                              /* shape; ring write index 0 */
            memset(v + 8, 0xFF, 0x80);                                /* empty dedup ring */
            AT(uint32_t, v, HV_SERIAL) = ++s_serial;
            s_hurtOf[i] = p;
        }
        AT(uint8_t, v, HV_CHANNEL) = CH_PLAYER_BODY;
        AT(uint8_t, v, HV_TESTMASK) = 0;
        AT(uint8_t *, v, HV_OWNER) = p;
        /* never called as an attacker (tests nothing); Actor_CollideAndPushPairApart only requires the
         * other volume's handler to be non-NULL before it pushes a monster body away from this one */
        AT(void *, v, HV_CB_ATTACKER) = s_okPush ? RF4(MON_RVA_Actor_CollideAndPushPairApart) : NULL;
        AT(void *, v, HV_CB_TARGET) = NULL;
        AT(uint32_t, v, HV_FLAGS) = (AT(uint32_t, v, HV_FLAGS) | 1) & ~0x40000002u;
        AT(int16_t, v, HV_X) = (int16_t)(AT(int16_t, v, HV_OFS_X) + (AT(int32_t, p, A_X) >> 12));
        AT(int16_t, v, HV_Y) = (int16_t)(AT(int16_t, v, HV_OFS_Y) + (AT(int32_t, p, A_Y) >> 12));
        AT(int16_t, v, HV_Z) = 0;
        register_volume(v);
    }
}

/* a volume touched puppet i's hurt volume (inside HitTask_Tick) */
static int auth_puppet_hit(uint8_t *a, uint8_t *b, int slot)
{
    uint8_t buf[sizeof(MonMsgHdr) + sizeof(MonHit)];
    MonHit *h = (MonHit *)(buf + sizeof(MonMsgHdr));
    uint8_t *src = AT(uint8_t *, a, HV_OWNER), *owner, *puppet = AT(uint8_t *, b, HV_OWNER);
    int proj, id, victim;
    if (s_role != ROLE_AUTH) return 2;
    /* a tracked monster's BODY: the game's own push apart (the monster gives way like before a player) */
    if (s_okPush && AT(void *, a, HV_CB_ATTACKER) == RF4(MON_RVA_Actor_CollideAndPushPairApart))
        return (src && a == AT(uint8_t *, src, A_BODY_VOL) && trk_id_of(src) >= 0) ? 0 : 2;
    if (AT(void *, a, HV_CB_ATTACKER) != RF4(MON_RVA_Combat_ResolveHit)) return 2;   /* triggers, other handlers */
    owner = resolve_owner(src, &proj);
    id = trk_id_of(owner);
    if (id < 0 || !puppet || hp_of(owner) <= 0) return 2;
    if (AT(int32_t, a, AI_BASE) == 0) return 2;
    victim = player_of_slot(slot);
    hit_from_volume(h, a, owner, proj);
    h->id = (uint8_t)id;
    h->gen = s_trk[id].gen;
    h->crit_q12 = 0;                     /* the victim uses its mirror's own crit chance */
    fill_hdr((MonMsgHdr *)buf, MK_ATTACK, victim, me_player());
    send_msg(buf, sizeof buf, 1, 1);
    hit_feedback(src, a, b, puppet);
    mp_log("monsters: id %d hit player %d (base %d, flags %X, serial %X)", id, victim, h->base_atk, h->atk_flags, h->serial);
    return 1;
}

/* Monster_TickValidateOrAcquireTarget's two calls of Monster_PickClosestVisibleTargetFromParty:
 * a tracked wild monster may also pick a puppet, by the same notice law (sight, FOV, moving or
 * within 64 sub-units; docs/42 section 7) */
static void *__fastcall pick_target_hook(uint8_t *ctx)
{
    uint8_t *best = (uint8_t *)((PickFn)RF4(MON_RVA_Monster_PickClosestVisibleTarget))(ctx);
    uint8_t *me, *stats, *scene;
    uint32_t sight, bestD;
    uint16_t fov;
    int i;
    if (!s_ok || s_role != ROLE_AUTH || !ctx || !mp_world_ready() || !(AT(uint32_t, ctx, CTX_FLAGS) & CTXF_WILD)) return best;
    me = AT(uint8_t *, ctx, CTX_ACTOR);
    if (!me || trk_id_of(me) < 0) return best;
    scene = RF4V(uint8_t *, MON_RVA_g_currentScene);
    if (scene && AT(uint8_t, scene, 4) && AT(uint8_t, scene, 4) != 7) return best;   /* as the original */
    stats = AT(uint8_t *, me, A_STATS);
    if (!stats) return best;
    sight = AT(uint16_t, stats, S_SIGHT);
    if (sight == 0xFFFF) sight = 0xFFFFFFFFu;
    fov = AT(uint16_t, stats, S_FOV);
    bestD = best ? dist_units(me, best) : sight;
    for (i = 1; i <= PUPPET_MAX_PEERS; i++) {
        uint8_t *p = s_pup[i], *node;
        uint32_t d;
        if (!p || task_dying(p) || (AT(uint32_t, p, A_FLAGS) & 0x10000000)) continue;
        node = AT(uint8_t *, p, A_NODE);
        if (node && (AT(uint32_t, node, N_FLAGS) & 1)) continue;
        d = dist_units(me, p);
        if (AT(uint16_t, stats, S_SIGHT) != 0xFFFF) {
            uint16_t ang = ((Atan2Fn)RF4(MON_RVA_Math_Atan2_Q12))(AT(int32_t, p, A_X) - AT(int32_t, me, A_X),
                                                                  AT(int32_t, p, A_Y) - AT(int32_t, me, A_Y));
            uint16_t f = AT(uint16_t, me, A_FACING), d1 = (uint16_t)(f - ang), d2 = (uint16_t)(ang - f);
            if ((d1 < d2 ? d1 : d2) > (uint16_t)(fov >> 1)) continue;
            if (!s_pupMoving[i] && d > 64) continue;
        }
        if (d < bestD) { bestD = d; best = p; }
    }
    return best;
}

/* authority: apply a remote player's hit on tracked monster h->id with Combat_ResolveHit, the
 * attacker's puppet dressed as the attacker (pvp.c's victim-side method). 1 = finished. */
static int apply_player_hit(const InHit *e)
{
    const MonHit *h = &e->h;
    Trk *t = (h->id < MON_IDS) ? &s_trk[h->id] : NULL;
    uint8_t *m, *p, *pstats, *body;
    uint8_t snapA[ACTOR_BYTES], snapS[STATS_BYTES];
    int32_t hp0, hp1, dx, dy;
    int64_t rc;
    if (!t || !t->actor || t->killSent || t->gen != h->gen || h->version != MON_VER || s_role != ROLE_AUTH) {
        send_result(e->from, h, MRF_DROPPED, 0, 0);
        return 1;
    }
    if (!field_ok()) return 0;
    m = t->actor;
    p = (uint8_t *)puppet_actor(slot_of_player(e->from));
    if (!p || task_dying(p) || actor_paused(p)) return 0;
    body = AT(uint8_t *, m, A_BODY_VOL);
    if (!body || actor_gone(m) || hp_of(m) <= 0) { send_result(e->from, h, MRF_DROPPED, 0, 0); return 1; }
    dx = (AT(int32_t, p, A_X) - AT(int32_t, m, A_X)) >> 12;
    dy = (AT(int32_t, p, A_Y) - AT(int32_t, m, A_Y)) >> 12;
    if (dx < -400 || dx > 400 || dy < -400 || dy > 400) { send_result(e->from, h, MRF_DROPPED, 0, 0); return 1; }

    volume_from_hit(h, p);
    pstats = AT(uint8_t *, p, A_STATS);
    memcpy(snapA, p, sizeof snapA);
    if (pstats) memcpy(snapS, pstats, sizeof snapS);
    AT(uint32_t, p, A_FLAGS) = 8;                    /* human, not player: no XP-on-hit, no player-only branches */
    AT(uint32_t, p, A_CONTROL) &= ~0x40000020u;
    if (h->flags & MHF_OWNER_BOOST) AT(uint32_t, p, A_MISC) |= 0x10000; else AT(uint32_t, p, A_MISC) &= ~0x10000u;
    AT(int32_t, p, A_Z) = 0;
    if (pstats) {
        memset(s_acc, 0, sizeof s_acc);
        AT(uint32_t, s_acc, 8) = h->acc_bits;
        AT(int32_t, pstats, S_CRIT) = h->crit_q12;
        AT(void *, pstats, S_ACCESSORY) = s_acc;
    }
    hp0 = hp_of(m);
    rc = ((ResolveFn)RF4(MON_RVA_Combat_ResolveHit))(s_atk, body);
    hp1 = hp_of(m);
    memcpy(p, snapA, sizeof snapA);
    if (pstats) memcpy(pstats, snapS, sizeof snapS);
    /* m +288 (last attacker) now points at the puppet: killer_of() reads it, puppets_update() scrubs it */
    if (hp1 <= 0 && hp0 > 0) t->killer = (uint8_t)e->from;
    send_result(e->from, h, (uint8_t)(MRF_APPLIED | (hp1 <= 0 ? MRF_KILLED : 0)), hp0 - hp1, 0);
    mp_log("monsters: player %d hit id %d: %s, HP %d -> %d (base %d)", e->from, h->id,
           rc ? "rejected" : "applied", hp0, hp1, h->base_atk);
    return 1;
}

/* ================================================================ mirror side */

static Mir *mir_live(int id)   /* the streamed (not parked) mirror of id */
{
    int i;
    for (i = 0; i < MAX_MIR; i++)
        if (s_mir[i].actor && !s_mir[i].released && !s_mir[i].parked && s_mir[i].id == id) return &s_mir[i];
    return NULL;
}
static Mir *mir_by_actor(const uint8_t *a)
{
    int i;
    if (!a) return NULL;
    for (i = 0; i < MAX_MIR; i++) if (s_mir[i].actor == a) return &s_mir[i];
    return NULL;
}
static Mir *mir_free(void)
{
    int i;
    for (i = 0; i < MAX_MIR; i++) if (!s_mir[i].actor) return &s_mir[i];
    /* destroys never seen (world teardown): reclaim a released entry, leaking its clip refs */
    for (i = 0; i < MAX_MIR; i++) if (s_mir[i].released) { memset(&s_mir[i], 0, sizeof s_mir[i]); return &s_mir[i]; }
    return NULL;
}
/* the newest streamed state of a mirror (NULL if none) */
static const MonState *mir_newest(const Mir *m)
{
    const RingEnt *best = NULL;
    int i;
    for (i = 0; i < RING; i++)
        if (m->ring[i].have && (!best || (int32_t)(m->ring[i].stamp - best->stamp) > 0)) best = &m->ring[i];
    return best ? &best->s : NULL;
}

static void __fastcall mir_noop(void *actor) { (void)actor; }

/* post-tick: render sync only (no physics, status damage or hit-volume registration) */
static void __fastcall mir_posttick(void *actor)
{
    uint8_t *a = (uint8_t *)actor, *node = AT(uint8_t *, a, A_NODE);
    Mir *m;
    if (AT(uint32_t, a, A_MISC) & 4) return;
    if (!node) return;
    ((ActorFn)RF4(MON_RVA_Actor_SyncSceneNodeTransformAndAnim))(actor);
    m = mir_by_actor(a);
    if (m && m->hidden && !m->released) AT(uint32_t, node, N_FLAGS) |= 1;
}

static void __fastcall mir_destroy(void *actor, void *arg)
{
    Mir *m = mir_by_actor((uint8_t *)actor);
    /* an entry reclaimed by mir_free (or lost) falls back to the default actor destroy */
    DestroyFn orig = (m && m->origDestroy) ? m->origDestroy : (DestroyFn)RF4(MON_RVA_Actor_DestroyAndFreeResources);
    if (m) {
        int i;
        uint8_t *gm = gate_mng();
        /* the reaper clears the slots from the countdown tick; this is the backstop */
        if (m->inKill && gm && AT(uint8_t *, gm, GM_KILL + 8 * m->killSlot) == actor) {
            AT(uint8_t *, gm, GM_KILL + 8 * m->killSlot) = NULL;
            if (AT(uint8_t, gm, GM_COUNT)) AT(uint8_t, gm, GM_COUNT)--;
        }
        for (i = 0; gm && i < 2; i++) {   /* a demoted gate still in its gate slot (its work dies with it) */
            uint8_t *w = AT(uint8_t *, gm, GM_GATE0 + 8 * i);
            if (w && AT(uint8_t *, w, GW_ACTOR) == actor) AT(uint8_t *, gm, GM_GATE0 + 8 * i) = NULL;
        }
        for (i = 0; i < m->nkeep; i++) ((ReleaseFn)RF4(MON_RVA_nsFileArchive_Release))(m->keep[i], 0);
        memset(m, 0, sizeof *m);
    }
    orig(actor, arg);
}

static void keep_clip(Mir *m, uint16_t id)
{
    int i;
    for (i = 0; i < m->nkeep; i++) if (m->keep[i] == id) return;
    if (m->nkeep == KEEP_CLIPS) {
        ((ReleaseFn)RF4(MON_RVA_nsFileArchive_Release))(m->keep[0], 0);
        memmove(m->keep, m->keep + 1, sizeof m->keep[0] * (KEEP_CLIPS - 1));
        m->nkeep--;
    }
    ((LoadFn)RF4(MON_RVA_nsFileArchive_Load))(id, 0x40, 0, 0);
    m->keep[m->nkeep++] = id;
}

/* remember the actor's own post-tick, destroy, control 0x40 and body-volume fields before we touch
 * them (adoption puts them back) */
static void mir_save_orig(Mir *m)
{
    uint8_t *task = AT(uint8_t *, m->actor, A_TASK), *v = AT(uint8_t *, m->actor, A_BODY_VOL);
    if (m->origSaved || !task) return;
    m->origPost = AT(void *, task, T_POST_TICK);
    m->origDestroy = AT(DestroyFn, task, T_DESTROY);
    m->had40 = (AT(uint32_t, m->actor, A_CONTROL) & 0x40) != 0;
    if (v) { m->bodyCh = AT(uint8_t, v, HV_CHANNEL); m->bodyMask = AT(uint8_t, v, HV_TESTMASK); m->bodyCb = AT(void *, v, HV_CB_ATTACKER); }
    m->origSaved = 1;
}

static void install_hooks(Mir *m)
{
    uint8_t *task = m->actor ? AT(uint8_t *, m->actor, A_TASK) : NULL;
    if (!task) return;
    mir_save_orig(m);
    AT(void *, task, T_TICK) = (void *)mir_noop;            /* non-NULL, or the scheduler skips pre/post too */
    AT(void *, task, T_POST_TICK) = (void *)mir_posttick;
    if (AT(void *, task, T_DESTROY) != (void *)mir_destroy) {
        if (AT(void *, task, T_DESTROY)) m->origDestroy = AT(DestroyFn, task, T_DESTROY);
        AT(void *, task, T_DESTROY) = (void *)mir_destroy;
    }
    AT(void *, m->actor, A_CB_ANIM_END) = (void *)mir_noop;
    /* skip the camera-range test: Actor_PreTickFrameCleanupAndDecay destroys an actor that is outside
     * the range (0x20000000) with its +56 timer at 0 and no control 0x200 */
    AT(uint32_t, m->actor, A_CONTROL) |= 0x40;
}

/* removed without a death (DESPAWN, other stream, role change): the game's destroy, no fx, no rewards */
static void mir_remove(Mir *m, const char *why)
{
    if (!m->actor || m->released) return;
    m->released = 1;
    if (!actor_gone(m->actor)) ((ActorFn)RF4(MON_RVA_Task_MarkForDestruction))(m->actor);
    mp_log("monsters: mirror id %d removed (%s)", m->id, why);
}

static void mir_remove_all(const char *why)
{
    int i;
    for (i = 0; i < MAX_MIR; i++) if (s_mir[i].actor) mir_remove(&s_mir[i], why);
    s_playValid = 0;
}

/* KILL: the game's own defeat cleanup (XP to the party, drop roll, PP, death fx, destroy), or, when
 * this PC gets no loot (killer-only rule), only the death sound + fx + destroy */
static void mir_kill(Mir *m, int killer)
{
    uint8_t *a = m->actor, *stats = AT(uint8_t *, a, A_STATS);
    int reward = !s_killerOnly || killer == me_player();
    if (m->released) return;
    m->released = 1;
    if (!stats || actor_gone(a)) return;
    AT(int32_t, stats, S_HP) = 0;
    memcpy(a + A_PREV, a + A_X, 8);                      /* drops land at prev x/y */
    memset(a + A_VEL, 0, 12);
    if (reward && (AT(uint32_t, a, A_FLAGS) & 4)) {
        ((ActorFn)RF4(MON_RVA_Actor_OnDefeatedCleanup))(a);
    } else {
        uint8_t payload[112];
        memset(payload, 0, sizeof payload);
        memcpy(payload, a + A_X, 8);
        AT(int32_t, payload, 8) = AT(int32_t, a, A_DEPTH);
        AT(int32_t, payload, 4) += 49152;
        AT(float, payload, 40) = (float)AT(int32_t, a, 0xB0) * (1.0f / 4096);
        ((SfxFn)RF4(MON_RVA_Sfx_PlayAtWorldPos))(SE_DEFEAT, AT(int32_t, a, A_X), AT(int32_t, a, A_Y), 1.0f);
        ((TriggerFn)RF4(MON_RVA_Action_TriggerAttacker))(RF4V(void *, MON_RVA_g_gameMainTask), 6, payload);
        if (!(AT(uint32_t, a, A_FLAGS) & 0x20))
            ((TriggerFn)RF4(MON_RVA_Action_TriggerAttacker))(RF4V(void *, MON_RVA_g_gameMainTask), 8, payload);
    }
    if (!actor_gone(a)) ((ActorFn)RF4(MON_RVA_Task_MarkForDestruction))(a);   /* gates, or no-reward path */
    mp_log("monsters: mirror id %d killed by player %d (%s)", m->id, killer == MON_NOBODY ? -1 : killer,
           reward ? "XP + drops here" : "no loot here");
}

/* put a mirror into the local kill list (companions fight it; room-clear checks, alerts see it) */
static void mir_enter_kill_list(Mir *m, int pref)
{
    uint8_t *gm = gate_mng();
    int i, slot = -1;
    if (!gm || m->inKill) return;
    if (pref >= 0 && pref < 10 && !AT(uint8_t *, gm, GM_KILL + 8 * pref)) slot = pref;
    for (i = 0; i < 10 && slot < 0; i++) if (!AT(uint8_t *, gm, GM_KILL + 8 * i)) slot = i;
    if (slot < 0) return;
    AT(uint8_t *, gm, GM_KILL + 8 * slot) = m->actor;
    AT(uint8_t, gm, GM_COUNT)++;
    m->inKill = 1;
    m->killSlot = slot;
}

static Mir *mir_spawn(const MonState *s, int32_t dx, uint32_t epoch)
{
    Mir *m;
    uint8_t *task, *a, *stats, *gm = gate_mng();
    if (!gm) return NULL;
    if (!((s->char_id >= 48 && s->char_id <= 253) || (s->char_id >= 359 && s->char_id < 392))) return NULL;
    if (!(m = mir_free())) return NULL;
    task = (uint8_t *)((SpawnAtPosFn)RF4(MON_RVA_Actor_SpawnAtPos))(RF4V(void *, MON_RVA_g_gameMainTask),
                                                                    s->char_id, 0, s->x + dx, s->y);
    a = task ? AT(uint8_t *, task, T_WORK) : NULL;
    if (!a) { mp_log("monsters: mirror spawn of char %u failed", s->char_id); return NULL; }
    memset(m, 0, sizeof *m);
    m->actor = a;
    m->id = s->id;
    m->gen = s->gen;
    m->chr = s->char_id;
    m->epoch = epoch;
    m->born = s_tick;
    install_hooks(m);
    stats = AT(uint8_t *, a, A_STATS);
    if (stats && s->level > AT(uint16_t, stats, S_LEVEL))
        ((LevelFn)RF4(MON_RVA_Actor_AdvanceLevelByDays))(a, (uint32_t)(s->level - AT(uint16_t, stats, S_LEVEL)));
    memset(a + A_VEL, 0, 12);
    AT(int32_t, a, A_X) = s->x + dx;
    AT(int32_t, a, A_Y) = s->y;
    AT(int32_t, a, A_Z) = s->z;
    AT(uint16_t, a, A_FACING) = s->facing;
    /* never in echo mode (the real monsters there count against the same 10-slot cap) */
    if (!s_echo && s->id < 10) mir_enter_kill_list(m, s->id);
    if (s->flags & MSF_FRESH) ((ActorFn)RF4(MON_RVA_Monster_PlaySpawnEntryFxAndSfx))(a);
    mp_log("monsters: mirror id %d gen %u spawned (char %u, level %u%s)", s->id, s->gen, s->char_id, s->level,
           m->inKill ? ", in kill list" : "");
    return m;
}

static int streamer_alive(int p);

static void on_states(int from, const uint8_t *msg, int len)
{
    const MonMsgHdr *h = (const MonMsgHdr *)msg;
    const MonState *st;
    uint32_t stamp, epoch;
    int i, n;
    int32_t dx = s_echo ? s_echoDx : 0;
    if (len < (int)sizeof(MonMsgHdr) + 8) return;
    n = h->count;
    if (len < (int)(sizeof(MonMsgHdr) + 8 + n * sizeof(MonState))) return;
    if (!field_ok() || h->room != room_id()) return;
    stamp = *(const uint32_t *)(msg + sizeof(MonMsgHdr));
    epoch = *(const uint32_t *)(msg + sizeof(MonMsgHdr) + 4);
    if (!s_echo) {
        if (s_role == ROLE_AUTH) {              /* two authorities on one room: the lower index keeps it */
            if (from < me_player()) s_yieldTo = from;
            return;
        }
        if (s_role == ROLE_OFF) {               /* arriving: someone already simulates this room */
            if (s_streamFrom < 0 || from < s_streamFrom) s_streamFrom = from;
            s_lastRx = s_tick;
            return;
        }
        if (from != s_streamFrom) {
            int i2;
            if (s_streamFrom >= 0 && streamer_alive(s_streamFrom) && from > s_streamFrom) return;
            mp_log("monsters: now mirroring player %d (was %d)", from, s_streamFrom);
            s_streamFrom = from;
            s_playValid = 0;
            s_newest = stamp;
            for (i2 = 0; i2 < MAX_MIR; i2++) {     /* stamps are per authority: start the rings over */
                memset(s_mir[i2].ring, 0, sizeof s_mir[i2].ring);
                s_mir[i2].lastStamp = 0;
            }
        }
    }
    if (epoch != s_mirEpoch) { s_mirEpoch = epoch; memset(s_deadGen, 0, sizeof s_deadGen); }
    if ((int32_t)(stamp - s_newest) < -600) { s_newest = stamp; s_playValid = 0; }   /* authority restarted */
    if ((int32_t)(stamp - s_newest) > 0) s_newest = stamp;
    s_lastRx = s_tick;
    st = (const MonState *)(msg + sizeof(MonMsgHdr) + 8);
    for (i = 0; i < n; i++) {
        const MonState *s = &st[i];
        Mir *m;
        RingEnt *r;
        if (s->id >= MON_IDS) continue;
        if (s_deadGen[s->id].valid && s_deadGen[s->id].gen == s->gen) continue;
        m = mir_live(s->id);
        if (m && (m->gen != s->gen || m->epoch != epoch)) { mir_remove(m, "new generation"); m = NULL; }
        if (!m) {
            if (s->flags & MSF_DYING) continue;
            if (!(m = mir_spawn(s, dx, epoch))) continue;
        }
        r = &m->ring[m->ringPos++ % RING];
        r->stamp = stamp;
        r->have = 1;
        r->s = *s;
        r->s.x += dx;
        if ((int32_t)(stamp - m->lastStamp) > 0 || !m->lastStamp) m->lastStamp = stamp;
    }
}

static void on_gates(const uint8_t *msg, int len)
{
    const MonMsgHdr *h = (const MonMsgHdr *)msg;
    const MonGate *g = (const MonGate *)(msg + sizeof(MonMsgHdr) + 4);
    uint32_t epoch;
    int i;
    if (len < (int)(sizeof(MonMsgHdr) + 4 + h->count * sizeof(MonGate))) return;
    epoch = *(const uint32_t *)(msg + sizeof(MonMsgHdr));
    for (i = 0; i < 2; i++) if (s_gateRec[i].valid && s_gateRec[i].epoch != epoch) s_gateRec[i].valid = 0;
    for (i = 0; i < h->count; i++) {
        if (g[i].id < MON_GATE_ID0 || g[i].id >= MON_IDS) continue;
        s_gateRec[g[i].id - MON_GATE_ID0].valid = 1;
        s_gateRec[g[i].id - MON_GATE_ID0].epoch = epoch;
        s_gateRec[g[i].id - MON_GATE_ID0].g = g[i];
    }
}

static void on_event(const uint8_t *msg, int len)
{
    const MonEvent *e = (const MonEvent *)(msg + sizeof(MonMsgHdr));
    Mir *m;
    if (len < (int)(sizeof(MonMsgHdr) + sizeof(MonEvent)) || e->id >= MON_IDS) return;
    s_deadGen[e->id].gen = e->gen;
    s_deadGen[e->id].valid = 1;
    if (e->id >= MON_GATE_ID0) s_gateRec[e->id - MON_GATE_ID0].valid = 0;
    m = mir_live(e->id);
    if (!m || m->gen != e->gen) return;
    if (e->kind == ME_KILL) mir_kill(m, e->killer);
    else mir_remove(m, "despawned on the authority");
}

/* attacker side: the authority's verdict on my hit -> damage number over the mirror */
static void on_result(const uint8_t *msg, int len)
{
    const MonResult *r = (const MonResult *)(msg + sizeof(MonMsgHdr));
    Mir *m;
    if (len < (int)(sizeof(MonMsgHdr) + sizeof(MonResult)) || r->id >= MON_IDS) return;
    if (!(r->flags & MRF_APPLIED) || r->damage <= 0 || !field_ok()) return;
    m = mir_live(r->id);
    if (!m) {   /* killed meanwhile: the actor may still be fading */
        int i;
        for (i = 0; i < MAX_MIR; i++) if (s_mir[i].actor && s_mir[i].id == r->id && s_mir[i].gen == r->gen) { m = &s_mir[i]; break; }
    }
    if (!m || actor_gone(m->actor)) return;
    ((DmgNumFn)RF4(MON_RVA_DamageNumber_Spawn))(m->actor, r->damage, AT(int32_t, m->actor, A_X), AT(int32_t, m->actor, A_Y), 0, 24, 0);
}

/* victim side: mirror h->id's attack lands on my slot 0 through Combat_ResolveHit. 1 = finished. */
static int apply_monster_attack(const InHit *e)
{
    const MonHit *h = &e->h;
    uint8_t *me = party(0), *mystats, *body, *a, *astats;
    uint8_t snapA[ACTOR_BYTES], snapS[STATS_BYTES];
    void *myLast;
    Mir *m;
    int32_t hp0, hp1, dx, dy;
    int64_t rc;
    if (h->version != MON_VER || h->id >= MON_IDS) return 1;
    if (!field_ok() || actor_paused(me)) return 0;
    m = mir_live(h->id);
    if (!m || m->gen != h->gen) return (s_deadGen[h->id].valid && s_deadGen[h->id].gen == h->gen) ? 1 : 0;
    a = m->actor;
    if (actor_gone(a)) return 1;
    mystats = AT(uint8_t *, me, A_STATS);
    body = AT(uint8_t *, me, A_BODY_VOL);
    if (!mystats || !body) return 1;
    dx = (AT(int32_t, a, A_X) - AT(int32_t, me, A_X)) >> 12;
    dy = (AT(int32_t, a, A_Y) - AT(int32_t, me, A_Y)) >> 12;
    if (dx < -400 || dx > 400 || dy < -400 || dy > 400) return 1;

    volume_from_hit(h, a);
    astats = AT(uint8_t *, a, A_STATS);
    memcpy(snapA, a, sizeof snapA);
    if (astats) memcpy(snapS, astats, sizeof snapS);
    myLast = AT(void *, me, A_LAST_ATTACKER);
    AT(uint32_t, a, A_CONTROL) &= ~0x40000020u;
    if (h->flags & MHF_OWNER_BOOST) AT(uint32_t, a, A_MISC) |= 0x10000; else AT(uint32_t, a, A_MISC) &= ~0x10000u;
    AT(int32_t, a, A_Z) = 0;
    hp0 = AT(int32_t, mystats, S_HP);
    rc = ((ResolveFn)RF4(MON_RVA_Combat_ResolveHit))(s_atk, body);
    hp1 = AT(int32_t, mystats, S_HP);
    memcpy(a, snapA, sizeof snapA);
    if (astats) memcpy(astats, snapS, sizeof snapS);
    AT(void *, me, A_LAST_ATTACKER) = myLast;           /* no pointer to a mirror left in slot 0 */
    mp_log("monsters: id %d hit me: %s, HP %d -> %d (base %d, flags %X)", h->id,
           rc ? "rejected by Combat_ResolveHit" : "applied", hp0, hp1, h->base_atk, h->atk_flags);
    return 1;
}

/* a local volume touched mirror m's body volume (inside HitTask_Tick) */
static int mirror_hit(uint8_t *a, uint8_t *b, Mir *m)
{
    uint8_t buf[sizeof(MonMsgHdr) + sizeof(MonHit)];
    MonHit *h = (MonHit *)(buf + sizeof(MonMsgHdr));
    uint8_t *src = AT(uint8_t *, a, HV_OWNER), *owner, *me = party(0);
    int proj, comp;
    if (m->released || m->parked || !me) return 2;
    /* a body (the player's, a companion's, a monster's): the game's own push apart, so the mirror is
     * as solid as a real monster. The mirror's own drift is discarded (mir_apply), so the other body
     * gives way by the push's half. No damage path: the handler only moves. */
    if (s_okPush && AT(void *, a, HV_CB_ATTACKER) == RF4(MON_RVA_Actor_CollideAndPushPairApart)) return 0;
    if (m->untouchable) return 2;
    if (AT(void *, a, HV_CB_ATTACKER) != RF4(MON_RVA_Combat_ResolveHit)) return 2;
    owner = resolve_owner(src, &proj);
    comp = owner && (owner == party(1) || owner == party(2));
    if (!owner || (owner != me && !comp)) return 2;   /* thrown items, NPCs, other monsters, mirrors */
    if (AT(int32_t, a, AI_BASE) == 0) return 2;
    hit_from_volume(h, a, owner, proj);
    h->id = (uint8_t)m->id;
    h->gen = m->gen;
    if (comp) h->flags |= MHF_COMPANION;
    h->acc_bits = ((CheckFlagFn)RF4(MON_RVA_Player_CheckStatusFlag))(me, 0xFFFFFFFFu);
    fill_hdr((MonMsgHdr *)buf, MK_HIT, s_echo ? 0 : s_streamFrom, s_echo ? 1 : me_player());
    send_msg(buf, sizeof buf, 1, 1);
    hit_feedback(src, a, b, m->actor);
    return 1;
}

/* mirrors' body volumes: ch2 as a monster body, testing nothing (never an attacker: no contact damage,
 * no push from its side), +0x98 = the push handler so other bodies' Actor_CollideAndPushPairApart
 * accepts it (that function requires the other volume's handler to be set) */
static void register_mirror_bodies(void)
{
    int i;
    for (i = 0; i < MAX_MIR; i++) {
        Mir *m = &s_mir[i];
        uint8_t *a = m->actor, *v;
        if (!a || m->released || m->parked || m->hidden || m->untouchable || actor_gone(a)) continue;
        if (AT(uint32_t, a, A_CONTROL) & 0x20000000) continue;         /* outside the camera range */
        v = AT(uint8_t *, a, A_BODY_VOL);
        if (!v) continue;
        AT(uint8_t, v, HV_CHANNEL) = CH_MONSTER_BODY;
        AT(uint8_t, v, HV_TESTMASK) = 0;
        AT(uint8_t *, v, HV_OWNER) = a;
        AT(void *, v, HV_CB_ATTACKER) = s_okPush ? RF4(MON_RVA_Actor_CollideAndPushPairApart) : NULL;
        AT(void *, v, HV_CB_TARGET) = NULL;
        AT(uint32_t, v, HV_FLAGS) = (AT(uint32_t, v, HV_FLAGS) | 1) & ~0x40000002u;
        AT(int16_t, v, HV_X) = (int16_t)(AT(int16_t, v, HV_OFS_X) + (AT(int32_t, a, A_X) >> 12));
        AT(int16_t, v, HV_Y) = (int16_t)(AT(int16_t, v, HV_OFS_Y) + (AT(int32_t, a, A_Y) >> 12));
        AT(int16_t, v, HV_Z) = 0;
        register_volume(v);
    }
}

/* sample mirror m at the playback clock and write it into the actor */
static void mir_apply(Mir *m, double play)
{
    const RingEnt *A = NULL, *Bn = NULL;
    MonState c;
    uint8_t *a = m->actor, *model, *node, *stats;
    float t = 0, animTime, rate;
    int i;
    memset(a + A_VEL, 0, 12);
    memset(a + A_DRIFT, 0, 8);                          /* pushes from local bodies never move a mirror */
    for (i = 0; i < RING; i++) {
        const RingEnt *r = &m->ring[i];
        if (!r->have) continue;
        if ((double)r->stamp <= play) { if (!A || (int32_t)(r->stamp - A->stamp) > 0) A = r; }
        else if (!Bn || (int32_t)(r->stamp - Bn->stamp) < 0) Bn = r;
    }
    if (!A) A = Bn;                                     /* nothing old enough yet: the oldest we have */
    if (!A) return;
    c = A->s;
    animTime = A->s.anim_time;
    if (Bn && Bn != A && Bn->stamp != A->stamp) {
        t = (float)((play - (double)A->stamp) / (double)(Bn->stamp - A->stamp));
        if (t < 0) t = 0;
        if (t > 1) t = 1;
        if (abs(Bn->s.x - A->s.x) < (64 << 12) && abs(Bn->s.y - A->s.y) < (64 << 12)) {
            c.x = A->s.x + (int32_t)((float)(Bn->s.x - A->s.x) * t);
            c.y = A->s.y + (int32_t)((float)(Bn->s.y - A->s.y) * t);
            c.z = A->s.z + (int32_t)((float)(Bn->s.z - A->s.z) * t);
            c.facing = (uint16_t)(A->s.facing + (int16_t)((float)(int16_t)(Bn->s.facing - A->s.facing) * t));
        }
        if (t >= 0.5f) { c.anim = Bn->s.anim; c.anim_ord = Bn->s.anim_ord; c.flags = Bn->s.flags; c.hp = Bn->s.hp; c.rate_q8 = Bn->s.rate_q8; }
        if (A->s.anim == Bn->s.anim && Bn->s.anim_time >= A->s.anim_time)
            animTime = A->s.anim_time + (Bn->s.anim_time - A->s.anim_time) * t;
        else if (t >= 0.5f) animTime = Bn->s.anim_time;
    }
    AT(int32_t, a, A_X) = c.x;
    AT(int32_t, a, A_Y) = c.y;
    AT(int32_t, a, A_Z) = c.z;
    AT(uint16_t, a, A_FACING) = c.facing;
    AT(uint16_t, a, A_MODEL_YAW) = c.model_yaw;
    if (c.scale) AT(int32_t, a, A_SCALE) = AT(int32_t, a, A_SCALE + 4) = AT(int32_t, a, A_SCALE + 8) = c.scale;
    m->hidden = (c.flags & MSF_HIDDEN) != 0;
    m->untouchable = (c.flags & MSF_UNTOUCHABLE) != 0;
    node = AT(uint8_t *, a, A_NODE);
    if (node && !m->hidden) AT(uint32_t, node, N_FLAGS) &= ~1u;
    stats = AT(uint8_t *, a, A_STATS);
    if (stats) {
        AT(int32_t, stats, S_HP) = c.hp > 0 ? c.hp : 1;   /* 0 only through mir_kill (cleanup reads it) */
        if (c.hp_max > 0) AT(int32_t, stats, S_HP_MAX) = c.hp_max;
    }
    /* animation, as puppet.c: load the new clip before releasing the old, pre-subtract the rate */
    model = AT(uint8_t *, a, A_MODEL);
    if (!model) return;
    if (c.anim && c.anim < 0x8000 && c.anim != (uint16_t)AT(uint32_t, a, A_ANIM_ID)) {
        uint32_t cur = AT(uint32_t, a, A_ANIM_ID);
        void *arc = ((LoadFn)RF4(MON_RVA_nsFileArchive_Load))(c.anim, 0x40, 0, 0);
        if (arc) {
            AT(uint32_t, a, A_ANIM_ID) = c.anim;
            ((ApplyAnimFn)RF4(MON_RVA_Actor_ApplyAnimArchiveToWidget))(model, arc);
            if (cur) ((ReleaseFn)RF4(MON_RVA_nsFileArchive_Release))((int)cur, 0);
            keep_clip(m, c.anim);
        }
    }
    AT(uint32_t, a, A_ANIM_ORD) = c.anim_ord;
    if (c.flags & MSF_LOOP) AT(uint32_t, model, N_FLAGS) |= M_FLAG_LOOP;
    else AT(uint32_t, model, N_FLAGS) &= ~M_FLAG_LOOP;
    rate = c.rate_q8 / 256.0f;
    if (rate == 0.0f) rate = 1.0f / 1024;
    AT(float, model, M_RATE) = rate;
    AT(float, model, M_TIME) = animTime - rate;
}

static void mirrors_tick(void)
{
    double target;
    int i;
    /* playback clock in authority ticks */
    target = (double)s_newest - INTERP_DELAY;
    if (!s_playValid) { s_play = target; s_playValid = 1; }
    else {
        double err;
        s_play += 1.0;
        err = target - s_play;
        if (err > 60.0 || err < -60.0) s_play = target;
        else s_play += err * 0.05;
        if (s_play > (double)s_newest) s_play = (double)s_newest;
    }
    for (i = 0; i < MAX_MIR; i++) {
        Mir *m = &s_mir[i];
        if (!m->actor || m->released) continue;
        if (actor_gone(m->actor)) { m->released = 1; continue; }     /* the game removed it */
        install_hooks(m);                               /* reassert: alerts/actions may switch the state tick */
        if (m->parked) { memset(m->actor + A_VEL, 0, 20); continue; }
        if (s_tick - s_lastRx < 30 && (m->lastStamp ? (int32_t)(s_newest - m->lastStamp) > MIRROR_STALE
                                                    : s_tick - m->born > 2 * MIRROR_STALE)) { mir_remove(m, "no longer streamed"); continue; }
        mir_apply(m, s_play);
    }
}

/* ================================================================ adoption and demotion (v2) */

/* a mirror becomes a real monster in place: the actor's own task callbacks, body volume and control
 * bit come back, and the AI script runs again (leader = its gate, or itself) */
static void promote_restore(Mir *m, uint8_t *leader)
{
    uint8_t *a = m->actor, *task = AT(uint8_t *, a, A_TASK), *v = AT(uint8_t *, a, A_BODY_VOL), *stats = AT(uint8_t *, a, A_STATS);
    void *fin = RF4(MON_RVA_Npc_FinalizeTeleportAndNotify);
    int i;
    /* the state tick and anim-end callback of a freshly spawned monster (Actor_SpawnByCharId), the
     * actor's own post-tick and destroy */
    AT(void *, task, T_TICK) = fin;
    AT(void *, task, T_POST_TICK) = m->origPost ? m->origPost : RF4(MON_RVA_Actor_PostTickEnvironmental);
    if (AT(void *, task, T_DESTROY) == (void *)mir_destroy)
        AT(void *, task, T_DESTROY) = m->origDestroy ? (void *)m->origDestroy : RF4(MON_RVA_Actor_DestroyAndFreeResources);
    AT(void *, a, A_CB_ANIM_END) = fin;
    if (!m->had40) AT(uint32_t, a, A_CONTROL) &= ~0x40u;
    if (v && m->origSaved) {
        AT(uint8_t, v, HV_CHANNEL) = m->bodyCh;
        AT(uint8_t, v, HV_TESTMASK) = m->bodyMask;
        AT(void *, v, HV_CB_ATTACKER) = m->bodyCb;
    }
    memset(a + A_VEL, 0, 20);
    {   /* the AI: the parked script task of a demoted monster, else a new one as Actor_SpawnFromSpawnDescriptor */
        uint8_t *ctx = AT(uint8_t *, a, A_AI_CTX);
        if (m->scriptTask && child_task(task, NULL, ctx) == m->scriptTask) {
            AT(void *, m->scriptTask, T_TICK) = RF4(MON_RVA_MonsterScript_RunnerTick);
            ((CtxFn)RF4(MON_RVA_MonsterScript_ResetContextState))(ctx);
            AT(uint8_t *, ctx, CTX_TARGET) = NULL;
            AT(uint8_t *, ctx, CTX_LEADER) = leader;
            AT(uint32_t, ctx, CTX_FLAGS) |= CTXF_WILD;
        } else if (stats && AT(int32_t, stats, S_AI_SCRIPT) != -1) {
            void *args[4];
            args[0] = task;
            args[1] = a;
            args[2] = leader;
            args[3] = (void *)(uintptr_t)1;     /* mode 1 = wild (ctx +0x28 bit 3) */
            ((ScriptSpawnFn)RF4(MON_RVA_MonsterScript_SpawnTask))(args);
        }
    }
    AT(uint32_t, task, T_FLAGS) = (AT(uint32_t, task, T_FLAGS) & ~0x5000000u) | 0x2000000u;   /* as the descriptor spawn */
    for (i = 0; i < m->nkeep; i++) ((ReleaseFn)RF4(MON_RVA_nsFileArchive_Release))(m->keep[i], 0);
    m->nkeep = 0;
}

/* the Gen archive of this room, as Encounter_TickMonsterSpawnSlots computes it; 0 = none */
static int gen_archive_id(uint16_t sel)
{
    uint8_t *mm = RF4V(uint8_t *, MON_RVA_g_minimapTask), *mw = mm ? AT(uint8_t *, mm, T_WORK) : NULL;
    const uint16_t *tab = (const uint16_t *)RF4(MON_RVA_g_encounterArchiveTable);
    int z = mw ? AT(uint8_t, mw, 52) : 0;
    if (sel == 44) z = 0;
    else if ((uint16_t)(sel - 861) <= 8) z = 22;
    else if ((uint16_t)(sel - 853) <= 4) z = 21;
    if (!tab[2 * z + 1]) return 0;
    return sel + tab[2 * z + 1] - tab[2 * z];
}

/* rebuild a gate from its record with the game's own Encounter_SpawnMonsterFromTemplate, into gate
 * slot `slot`. Returns the behaviour work (NULL = failed). */
static uint8_t *gate_create(const MonGate *g, int slot, int32_t dx)
{
    uint8_t *gm = gate_mng(), *arc, *w, *a, *st, *node, tpl[32];
    uint16_t sel = s_stashSel ? s_stashSel : room_id();
    uint32_t npat, off, nent;
    uint16_t kind;
    int arcId = gen_archive_id(sel);
    if (!gm || !arcId || AT(uint8_t *, gm, GM_GATE0 + 8 * slot)) return NULL;
    arc = (uint8_t *)((LoadFn)RF4(MON_RVA_nsFileArchive_Load))(arcId, 2, sel, arcId);
    if (!arc) return NULL;
    npat = AT(uint32_t, arc, 24);
    off = g->pattern < npat ? AT(uint32_t, arc, 24 + 4 * (g->pattern + 1)) : 0;
    nent = off ? AT(uint32_t, arc, off) : 0;
    kind = g->entry < nent ? AT(uint16_t, arc, off + 4 + 24 * g->entry) : 0;
    if (!kind || kind != g->char_id || (uint16_t)(kind - 48) <= 0xCD) {
        ((ReleaseFn)RF4(MON_RVA_nsFileArchive_Release))(arcId, 0);
        mp_log("monsters: gate id %u: Gen %d pattern %u entry %u does not match char %u (got %u); not rebuilt",
               g->id, arcId, g->pattern, g->entry, g->char_id, kind);
        return NULL;
    }
    memset(tpl, 0, sizeof tpl);
    AT(void *, tpl, 0) = AT(void *, gm, GM_TASK);           /* the tick's g_currentTask = the gate_mng task */
    AT(uint16_t, tpl, 8) = kind;
    AT(uint16_t, tpl, 10) = g->pattern;
    AT(uint16_t, tpl, 12) = g->entry;
    AT(uint16_t, tpl, 14) = (uint16_t)(g->x + (dx >> 12));
    AT(uint16_t, tpl, 16) = g->y;
    AT(void *, tpl, 24) = arc + 24;
    AT(uint32_t, arc, 12) |= 2;                             /* as the tick does to the loaded archive */
    AT(uint32_t, arc, 8) = 0;
    w = ((GateSpawnFn)RF4(MON_RVA_Encounter_SpawnMonsterFromTemplate))(tpl, arc);
    ((ReleaseFn)RF4(MON_RVA_nsFileArchive_Release))(arcId, 0);
    a = w ? AT(uint8_t *, w, GW_ACTOR) : NULL;
    if (!a) return NULL;
    AT(uint8_t *, gm, GM_GATE0 + 8 * slot) = w;
    if (AT(uint8_t, gm, GM_CURSOR) < slot + 1) AT(uint8_t, gm, GM_CURSOR) = (uint8_t)(slot + 1);
    st = AT(uint8_t *, a, A_STATS);
    if (st && g->level > AT(uint16_t, st, S_LEVEL))
        ((LevelFn)RF4(MON_RVA_Actor_AdvanceLevelByDays))(a, (uint32_t)(g->level - AT(uint16_t, st, S_LEVEL)));
    if (st) {
        if (g->hp_max > 0) AT(int32_t, st, S_HP_MAX) = g->hp_max;
        AT(int32_t, st, S_HP) = g->hp > 0 ? g->hp : 1;
    }
    AT(int32_t, a, A_X) = ((int32_t)g->x << 12) + dx;
    AT(int32_t, a, A_Y) = (int32_t)g->y << 12;
    AT(uint32_t, a, A_CONTROL) = (AT(uint32_t, a, A_CONTROL) & ~0x24u) | g->ctrl;
    node = AT(uint8_t *, a, A_NODE);
    if (node) { if (g->hidden) AT(uint32_t, node, N_FLAGS) |= 1; else AT(uint32_t, node, N_FLAGS) &= ~1u; }
    memcpy(w + GW_WAVE, g->wave, 8);
    memcpy(w + GW_SPAWN, g->spawn, 80);
    memcpy(w + GW_TAIL, g->tail, 5);
    memset(w + GW_LIST, 0, 80);                             /* filled with the adopted members below */
    AT(uint8_t, w, GW_ENGAGED) = 0;
    mp_log("monsters: gate id %u gen %u rebuilt in slot %d (Gen %d pattern %u entry %u, HP %d/%d, state %u)",
           g->id, g->gen, slot, arcId, g->pattern, g->entry, g->hp, g->hp_max, AT(uint16_t, w, GW_WAVE));
    return w;
}

/* this PC becomes the authority of the room by taking over the mirrors of `epoch` (parkedOnly: echo
 * test, only the parked ones). Gates are rebuilt from their records, monsters are made real in place. */
static void set_role_raw(int r, const char *why);

static void adopt_all(uint32_t epoch, int spawned, int parkedOnly)
{
    uint8_t *gm = gate_mng(), *gateW[2] = { NULL, NULL };
    int32_t dx = (s_echo && !parkedOnly) ? s_echoDx : 0;
    int i, g, nMon = 0, nGate = 0;
    if (!gm || !s_okAdopt) {
        mp_log("monsters: adoption unavailable (%s); fresh start", gm ? "functions not verified" : "no gate manager");
        if (!parkedOnly) { mir_remove_all("cannot adopt"); s_epoch = (uint32_t)GetTickCount() ^ ((uint32_t)me_player() << 28) ^ s_tick; }
        set_role_raw(ROLE_AUTH, "adoption unavailable");
        return;
    }
    /* 1. gates */
    for (g = 0; g < 2; g++) {
        int id = MON_GATE_ID0 + g, j, slot;
        const GateRec *rec = &s_gateRec[g];
        Mir *gmir = NULL;
        for (j = 0; j < MAX_MIR; j++) {
            Mir *m = &s_mir[j];
            if (m->actor && !m->released && m->id == id && (parkedOnly ? m->parked : (!m->parked && m->epoch == epoch))) { gmir = m; break; }
        }
        if (gmir) {
            for (j = 0; j < 2; j++) {            /* a demoted gate still in a gate slot: free the slot */
                uint8_t *w = AT(uint8_t *, gm, GM_GATE0 + 8 * j);
                if (w && AT(uint8_t *, w, GW_ACTOR) == gmir->actor) AT(uint8_t *, gm, GM_GATE0 + 8 * j) = NULL;
            }
            mir_remove(gmir, "gate rebuilt by adoption");
        }
        if (!rec->valid || rec->epoch != epoch || rec->g.hp <= 0) continue;
        if (gmir && gmir->gen != rec->g.gen) continue;   /* the record is of an older gate */
        if (s_trk[id].actor) continue;
        slot = !AT(uint8_t *, gm, GM_GATE0 + 8 * g) ? g : !AT(uint8_t *, gm, GM_GATE0 + 8 * (1 - g)) ? 1 - g : -1;
        if (slot < 0) continue;
        if ((gateW[g] = gate_create(&rec->g, slot, dx)) != NULL) {
            trk_begin(id, AT(uint8_t *, gateW[g], GW_ACTOR), 10 + slot, rec->g.gen);
            s_trk[id].spawnTick = s_tick - 60;
            nGate++;
        }
    }
    /* 2. monsters, in place */
    for (i = 0; i < MAX_MIR; i++) {
        Mir *m = &s_mir[i];
        const MonState *s;
        uint8_t *a = m->actor, *leader;
        int id, slot, gidx;
        if (!a || m->released || m->id >= MON_GATE_ID0) continue;
        if (parkedOnly ? !m->parked : (m->parked || m->epoch != epoch)) continue;
        if (actor_gone(a)) { m->released = 1; continue; }
        s = mir_newest(m);
        if (s && (s->flags & MSF_DYING)) {       /* died on the old authority; its KILL never came */
            send_event_raw(m->id, m->gen, m->chr, MON_NOBODY, AT(int32_t, a, A_X), AT(int32_t, a, A_Y), ME_KILL);
            mir_kill(m, MON_NOBODY);
            continue;
        }
        if (!m->inKill) mir_enter_kill_list(m, m->id);
        if (!m->inKill) { mir_remove(m, "no free kill-list slot to adopt into"); continue; }
        slot = m->killSlot;
        id = s_trk[m->id].actor ? trk_alloc(slot) : m->id;
        if (id < 0 || id >= MON_GATE_ID0) { mir_remove(m, "no free id"); continue; }
        gidx = s ? s->gate - 1 : m->gateOf - 1;
        if (gidx < 0 || gidx > 1) gidx = -1;
        leader = gidx >= 0 && gateW[gidx] ? AT(uint8_t *, gateW[gidx], GW_ACTOR) : a;
        {
            uint8_t gen = m->gen;
            promote_restore(m, leader);
            memset(m, 0, sizeof *m);                /* our hooks are gone: the entry is free */
            trk_begin(id, a, slot, gen);
        }
        s_trk[id].spawnTick = s_tick - 60;
        if (gidx >= 0 && gateW[gidx]) {
            uint8_t *w = gateW[gidx];
            int j;
            for (j = 0; j < 10; j++) if (!AT(uint8_t *, w, GW_LIST + 8 * j)) { AT(uint8_t *, w, GW_LIST + 8 * j) = a; AT(uint8_t, w, GW_ENGAGED)++; break; }
        }
        nMon++;
    }
    if (!parkedOnly) mir_remove_all("left over after adoption");   /* gates without a record, other epochs */
    s_epoch = epoch;
    if (spawned || nGate || nMon) { s_stashSel = 0; s_spawned = 1; }
    set_role_raw(ROLE_AUTH, "adopted");
    mp_log("monsters: adopted room %u (epoch %08X): %d gates rebuilt, %d monsters made real%s", room_id(), epoch,
           nGate, nMon, s_stashSel ? "; the room's spawn request is still pending" : "");
}

/* the authority stops simulating: its monsters become mirrors in place (parked = echo test) */
static void demote_all(int parked)
{
    uint8_t *gm = gate_mng();
    int i, n = 0;
    for (i = 0; i < MON_IDS; i++) {
        Trk *t = &s_trk[i];
        uint8_t *a = t->actor, *task;
        Mir *m;
        if (!a || t->killSent || !trk_in_slot(i) || actor_gone(a) || !(m = mir_free())) {
            if (a && !t->killSent && trk_in_slot(i) && !actor_gone(a)) ((ActorFn)RF4(MON_RVA_Task_MarkForDestruction))(a);
            t->actor = NULL; t->killSent = 0;
            continue;
        }
        task = AT(uint8_t *, a, A_TASK);
        memset(m, 0, sizeof *m);
        m->actor = a;
        m->id = i;
        m->gen = t->gen;
        m->chr = t->chr;
        m->epoch = s_epoch;
        m->parked = (uint8_t)parked;
        m->born = s_tick;
        mir_save_orig(m);
        if (t->forcedNear) m->had40 = t->hadNearBit;
        if (i >= MON_GATE_ID0) {                  /* the gate keeps its slot; its wave logic stops */
            m->behTask = child_task(task, RF4(MON_RVA_Companion_TickAI), NULL);
            if (m->behTask) AT(void *, m->behTask, T_TICK) = (void *)mir_noop;
        } else {
            uint8_t *ctx = AT(uint8_t *, a, A_AI_CTX);
            m->inKill = gm && t->slot < 10 && AT(uint8_t *, gm, GM_KILL + 8 * t->slot) == a;
            m->killSlot = t->slot;
            m->scriptTask = ctx ? child_task(task, NULL, ctx) : NULL;
            {   int gid = gm ? gate_id_of_member(gm, a) : -1;   /* gates (ids 10/11) are demoted after the monsters */
                m->gateOf = (uint8_t)(gid >= 0 ? gid - MON_GATE_ID0 + 1 : 0); }
            if (m->scriptTask) AT(void *, m->scriptTask, T_TICK) = (void *)mir_noop;
        }
        install_hooks(m);
        memset(a + A_VEL, 0, 20);
        t->actor = NULL;
        t->killSent = 0;
        n++;
    }
    s_mirEpoch = s_epoch;
    mp_log("monsters: %d monsters turned into mirrors in place%s", n, parked ? " (parked)" : "");
}

/* ================================================================ the pair-handler callback */

static int __fastcall mon_pair_cb(void *av, void *bv)
{
    uint8_t *a = (uint8_t *)av, *b = (uint8_t *)bv, *src, *o;
    Mir *m;
    int i, proj;
    if (!s_ok || s_role == ROLE_OFF || !a || !b || !mp_world_ready()) return 0;
    for (i = 1; i <= PUPPET_MAX_PEERS; i++) if (b == s_hurt[i]) return auth_puppet_hit(a, b, i);
    if ((m = mir_by_actor(AT(uint8_t *, b, HV_OWNER))) != NULL && AT(uint8_t *, m->actor, A_BODY_VOL) == b)
        return mirror_hit(a, b, m);
    /* anything a mirror owns (its own volumes, spells it might spawn) never lands locally */
    src = AT(uint8_t *, a, HV_OWNER);
    o = resolve_owner(src, &proj);
    if (o && mir_by_actor(o)) return 2;
    return 0;
}

/* ================================================================ taming (v2) */

static void send_tame_result(int to, const MonTame *t, int16_t roll)
{
    uint8_t buf[sizeof(MonMsgHdr) + sizeof(MonTameResult)];
    MonTameResult *r = (MonTameResult *)(buf + sizeof(MonMsgHdr));
    fill_hdr((MonMsgHdr *)buf, MK_TAME_RESULT, to, me_player());
    memset(r, 0, sizeof *r);
    r->id = t->id;
    r->gen = t->gen;
    r->roll = roll;
    send_msg(buf, sizeof buf, 1, 0);
}

static void send_tame(Mir *m, uint8_t kind, uint16_t item, uint8_t ilevel)
{
    uint8_t buf[sizeof(MonMsgHdr) + sizeof(MonTame)];
    MonTame *t = (MonTame *)(buf + sizeof(MonMsgHdr));
    uint8_t *st = party(0) ? AT(uint8_t *, party(0), A_STATS) : NULL;
    fill_hdr((MonMsgHdr *)buf, MK_TAME, s_echo ? 0 : s_streamFrom, s_echo ? 1 : me_player());
    memset(t, 0, sizeof *t);
    t->id = (uint8_t)m->id;
    t->gen = m->gen;
    t->kind = kind;
    t->item = item;
    t->item_level = ilevel;
    t->giver_level = st ? AT(uint16_t, st, S_LEVEL) : 1;
    send_msg(buf, sizeof buf, 1, 1);
    mp_log("monsters: %s mirror id %d sent to the authority (item %u, level %u)", kind == MT_ITEM ? "fed" : "petted",
           m->id, item, ilevel);
}

static int mirror_for_tame(uint8_t *mon, Mir **out)
{
    Mir *m;
    if (!s_ok || !s_okTame || !mon || !mp_world_ready() || !(s_role == ROLE_MIRROR || s_echo)) return 0;
    if (!(m = mir_by_actor(mon)) || m->released || m->parked || m->id >= MON_GATE_ID0) return 0;
    *out = m;
    return 1;
}

/* Player_TickFieldInteraction (give in hand) / Combat_IsImmuneToHit (thrown food): the roll call.
 * On a mirror it goes to the authority; -1 here = no local reaction (the item is spent as usual). */
static int16_t __fastcall tame_roll_hook(uint8_t *mon, uint8_t *item)
{
    Mir *m;
    if (item && mirror_for_tame(mon, &m)) {
        send_tame(m, MT_ITEM, (uint16_t)(AT(uint16_t, item, 0) & 0x7FF), AT(uint8_t, item, 4));
        return -1;
    }
    return ((RollFn)RF4(MON_RVA_MonsterTame_Roll))(mon, item);
}

/* Player_TickBrushOrShearPet: petting a wild mirror bumps the authority's counter */
static char __fastcall tame_pet_hook(uint8_t *actor)
{
    Mir *m;
    if (mirror_for_tame(actor, &m)) { send_tame(m, MT_PET, 0, 0); return 1; }
    return ((PetFn)RF4(MON_RVA_MonsterFarm_HandlePet))(actor);
}

/* authority: a tame attempt on tracked monster t->id. 1 = finished. */
static int apply_tame(const InTame *e)
{
    const MonTame *t = &e->m;
    Trk *k = t->id < MON_GATE_ID0 ? &s_trk[t->id] : NULL;
    uint8_t *a, *me = party(0), *ms;
    if (!k || !k->actor || k->killSent || k->gen != t->gen || s_role != ROLE_AUTH) {
        if (t->kind == MT_ITEM) send_tame_result(e->from, t, -1);
        return 1;
    }
    a = k->actor;
    if (!field_ok() || actor_paused(a) || !me) return 0;
    if (actor_gone(a) || hp_of(a) <= 0) { if (t->kind == MT_ITEM) send_tame_result(e->from, t, -1); return 1; }
    if (t->kind == MT_PET) {
        ((PetFn)RF4(MON_RVA_MonsterFarm_HandlePet))(a);
        return 1;
    }
    {
        uint8_t fake[28];
        uint16_t lv0;
        int16_t roll;
        memset(fake, 0, sizeof fake);
        AT(uint16_t, fake, 0) = t->item;
        fake[4] = t->item_level;
        ms = AT(uint8_t *, me, A_STATS);
        if (!ms) return 1;
        lv0 = AT(uint16_t, ms, S_LEVEL);
        AT(uint16_t, ms, S_LEVEL) = t->giver_level;             /* the roll's level gap is the giver's */
        roll = ((RollFn)RF4(MON_RVA_MonsterTame_Roll))(a, fake);
        AT(uint16_t, ms, S_LEVEL) = lv0;
        send_tame_result(e->from, t, roll);
        if (roll > 180) {
            /* tamed: the giver's PC finishes it on its own copy (barn entry, naming, companion); here
             * the monster goes silently and every mirror gets DESPAWN */
            ((ActorFn)RF4(MON_RVA_Task_MarkForDestruction))(a);
        } else if (roll >= 0) {
            ((StashFn)RF4(MON_RVA_MonsterTame_Stash))(a, (uint16_t)roll);   /* eat, shake off: streamed */
        }
        mp_log("monsters: player %d fed id %d (item %u): roll %d", e->from, t->id, t->item, roll);
    }
    return 1;
}

/* giver: the authority accepted the tame. The mirror becomes a real monster here and runs the game's
 * own success reaction: MonsterTame_TickReactionAndFinalize registers it in the (shared) barn table,
 * queues the naming event and makes it this player's companion. */
static void finish_tames(void)
{
    int i;
    for (i = 0; i < s_tameOkN; i++) {
        Mir *m = mir_live(s_tameOk[i].id);
        uint8_t *a;
        if (!m || m->gen != s_tameOk[i].gen || actor_gone(m->actor)) continue;
        a = m->actor;
        promote_restore(m, a);
        memset(m, 0, sizeof *m);
        ((StashFn)RF4(MON_RVA_MonsterTame_Stash))(a, (uint16_t)s_tameOk[i].roll);
        mp_log("monsters: tamed id %d: finishing it here", s_tameOk[i].id);
    }
    s_tameOkN = 0;
}

static void run_tames(void)
{
    int i, n = s_inTameN;
    InTame keep[IN_Q];
    int nk = 0;
    for (i = 0; i < n; i++) {
        InTame *e = &s_inTame[i];
        if (apply_tame(e)) continue;
        if (s_tick - e->t > IN_TIMEOUT) { if (e->m.kind == MT_ITEM) send_tame_result(e->from, &e->m, -1); continue; }
        keep[nk++] = *e;
    }
    memcpy(s_inTame, keep, nk * sizeof keep[0]);
    s_inTameN = nk;
}

/* ================================================================ gate_mng tick and roles */

/* replaces gate_mng's Encounter_TickMonsterSpawnSlots at runtime: while this PC is not the settled
 * authority of its room, the map-load spawn request (+98) is withheld, so no gate (and no wave) is
 * spawned here. The reaping in the original keeps running for the kill list. */
static void __fastcall gate_tick(uint8_t *work)
{
    if (s_ok && work && !maze_room(room_id()) && !(s_role == ROLE_AUTH && s_settle >= SETTLE_TICKS)) {
        uint16_t sel = AT(uint16_t, work, GM_SELECTOR);
        if (sel) { s_stashSel = sel; AT(uint16_t, work, GM_SELECTOR) = 0; }
    }
    ((GateTickFn)RF4(MON_RVA_Encounter_TickMonsterSpawnSlots))(work);
}

static void install_gate_tick(void)
{
    uint8_t *gm, *task;
    if (!RF4V(void *, MON_RVA_g_currentMapTask)) return;
    gm = gate_mng();
    task = gm ? AT(uint8_t *, gm, GM_TASK) : NULL;
    if (task && AT(void *, task, T_TICK) == RF4(MON_RVA_Encounter_TickMonsterSpawnSlots))
        AT(void *, task, T_TICK) = (void *)gate_tick;
}

static void rearm_spawner(void)
{
    uint8_t *gm = gate_mng();
    if (!gm || !s_stashSel) return;
    if (!AT(void *, gm, GM_GATE0) && !AT(void *, gm, GM_GATE0 + 8)) AT(uint8_t, gm, GM_CURSOR) = 0;
    if (AT(uint8_t, gm, GM_CURSOR) < 2) {
        AT(uint16_t, gm, GM_SELECTOR) = s_stashSel;
        mp_log("monsters: spawn request %u released (this PC simulates room %u)", s_stashSel, room_id());
    }
    s_stashSel = 0;
}

/* entering MIRROR from OFF: gates this PC's spawner placed before the role was known go, with every
 * kill-list monster that is not a mirror and that one of those gates spawned. Only actors still in a
 * gate_mng slot are touched. */
static void kill_local_spawns(void)
{
    uint8_t *gm = gate_mng();
    int g, i;
    if (!gm) return;
    for (i = 0; i < 10; i++) {
        uint8_t *a = AT(uint8_t *, gm, GM_KILL + 8 * i);
        if (a && !mir_by_actor(a) && gate_member(gm, a) && !actor_gone(a))
            ((ActorFn)RF4(MON_RVA_Task_MarkForDestruction))(a);
    }
    for (g = 0; g < 2; g++) {
        uint8_t *w = AT(uint8_t *, gm, GM_GATE0 + 8 * g), *a = w ? AT(uint8_t *, w, GW_ACTOR) : NULL;
        if (a && !mir_by_actor(a) && !actor_gone(a)) {
            ((ActorFn)RF4(MON_RVA_Task_MarkForDestruction))(a);
            if (!s_stashSel) s_stashSel = room_id();
            mp_log("monsters: own gate %d removed (another player simulates room %u)", g, room_id());
        }
    }
}

static const char *role_name(int r) { return r == ROLE_AUTH ? "authority" : r == ROLE_MIRROR ? "mirror" : "off"; }

static void set_role_raw(int r, const char *why)
{
    if (r == s_role) return;
    mp_log("monsters: room %u role %s -> %s (%s)", room_id(), role_name(s_role), role_name(r), why);
    s_role = r;
    s_roleSince = s_tick;
    s_yieldTo = -1;
    if (r == ROLE_MIRROR) { s_playValid = 0; s_newest = 0; }   /* stamps are per authority */
}

static void go_off(const char *why)
{
    if (s_role == ROLE_MIRROR && !s_echo) mir_remove_all("this PC is no longer a mirror");
    trk_clear_all(0);
    s_streamFrom = -1;
    set_role_raw(ROLE_OFF, why);
}

static void go_auth_fresh(const char *why)
{
    if (s_role == ROLE_MIRROR && !s_echo) mir_remove_all("this PC simulates the room now");
    s_streamFrom = -1;
    s_epoch = (uint32_t)GetTickCount() ^ ((uint32_t)me_player() << 28) ^ (s_tick << 8);
    if (!s_epoch) s_epoch = 1;
    s_spawned = 0;
    set_role_raw(ROLE_AUTH, why);
}

static void go_mirror(int from, const char *why)
{
    if (s_role == ROLE_OFF) kill_local_spawns();
    s_streamFrom = from;
    set_role_raw(ROLE_MIRROR, why);
}

/* ---------------------------------------------------------------- who simulates (v2) */

static int peer_rx_fresh(int p)  { return p >= 0 && p < MON_PLAYERS && s_peers[p].rx && s_tick - s_peers[p].rx < PEER_FRESH; }
static int peer_on_room(int p)   { return peer_rx_fresh(p) && s_peers[p].room == room_id(); }

/* is player p still simulating my room? Its presence decides when fresh, else its stream */
static int streamer_alive(int p)
{
    if (p < 0 || p >= MON_PLAYERS) return 0;
    if (s_echo) return 1;
    if (peer_rx_fresh(p)) return s_peers[p].room == room_id() && (s_peers[p].flags & MPF_AUTH);
    return s_tick - s_lastRx < PEER_FRESH;
}

static int force_mirror(void)   /* test switch (docs_monsters.md 9c): never simulate while another player is here */
{
    char v[8];
    return GetEnvironmentVariableA("RF4MP_MON_FORCE_MIRROR", v, sizeof v) > 0 && mp_map_others() > 0;
}

/* the next authority among the players on this room: the lowest index that is not away (all away:
 * the lowest). `skip` = a player that cannot take it. */
static int successor(int skip)
{
    int me = me_player(), p, best = -1, bestAny = -1;
    for (p = 0; p < MON_PLAYERS; p++) {
        int here, away;
        if (p == skip) continue;
        if (p == me) { here = !force_mirror(); away = s_away; }
        else { here = peer_on_room(p); away = here && (s_peers[p].flags & MPF_AWAY); }
        if (!here) continue;
        if (bestAny < 0) bestAny = p;
        if (!away && best < 0) best = p;
    }
    return best >= 0 ? best : bestAny;
}

static int any_peer_on_room(void)
{
    int p;
    for (p = 0; p < MON_PLAYERS; p++) if (p != me_player() && peer_on_room(p)) return 1;
    return 0;
}

static void handoff_to(int c)
{
    uint8_t buf[sizeof(MonMsgHdr) + sizeof(MonHandoff)];
    MonHandoff *hf = (MonHandoff *)(buf + sizeof(MonMsgHdr));
    capture_and_send(1);
    capture_gates(1);
    fill_hdr((MonMsgHdr *)buf, MK_HANDOFF, c, me_player());
    memset(hf, 0, sizeof *hf);
    hf->epoch = s_epoch;
    hf->flags = (uint8_t)(s_spawned ? MPF_SPAWNED : 0);
    send_msg(buf, sizeof buf, 1, 0);
    mp_log("monsters: paused for %u ticks: room %u handed to player %d", s_pausedTicks, room_id(), c);
    demote_all(0);
    s_streamFrom = c;
    s_lastRx = s_tick;
    set_role_raw(ROLE_MIRROR, "handed off while paused");
}

static void role_tick(void)
{
    int me = me_player(), p;
    if (s_echo) {
        if (s_role != ROLE_AUTH && !s_echoAdoptAt) go_auth_fresh("local echo");
        return;
    }
    switch (s_role) {
    case ROLE_OFF:
        if (s_settle < SETTLE_TICKS) return;
        /* someone already simulates this room: mirror it (sticky authority, no respawn) */
        for (p = 0; p < MON_PLAYERS; p++)
            if (p != me && peer_on_room(p) && (s_peers[p].flags & MPF_AUTH)) { go_mirror(p, "the room is simulated already"); return; }
        if (s_streamFrom >= 0 && s_tick - s_lastRx < PEER_FRESH) { go_mirror(s_streamFrom, "a stream arrived"); return; }
        if (!any_peer_on_room() && mp_map_others() == 0) { go_auth_fresh("alone on the room"); return; }
        if (s_settle >= SETTLE_TICKS + ARRIVE_WAIT) {
            int s = successor(-1);
            if (s == me || s < 0) go_auth_fresh("nobody simulates the room");
            else go_mirror(s, "waiting for the elected player");
        }
        break;
    case ROLE_AUTH:
        if (s_yieldTo >= 0 && s_yieldTo < me) {
            int to = s_yieldTo;
            mp_log("monsters: player %d simulates room %u too; yielding", to, room_id());
            demote_all(0);
            if (!s_stashSel) s_stashSel = room_id();
            s_streamFrom = to;
            s_lastRx = s_tick;
            set_role_raw(ROLE_MIRROR, "lower player index keeps the room");
            return;
        }
        s_yieldTo = -1;
        if (s_away && s_tick - s_roleSince >= HANDOFF_HOLD) {
            int c = successor(me);
            if (c >= 0 && c != me && !(s_peers[c].flags & MPF_AWAY)) handoff_to(c);
        }
        break;
    case ROLE_MIRROR:
        if (streamer_alive(s_streamFrom)) return;
        if (s_tick - s_roleSince < SUCCESSION_GRACE && s_tick - s_lastRx < SUCCESSION_GRACE) return;
        {
            int s = successor(s_streamFrom);
            if (s == me) {
                int spawned = s_streamFrom >= 0 && s_streamFrom < MON_PLAYERS && (s_peers[s_streamFrom].flags & MPF_SPAWNED);
                mp_log("monsters: player %d stopped simulating room %u; adopting", s_streamFrom, room_id());
                adopt_all(s_mirEpoch, spawned, 0);
            } else if (s >= 0 && s != s_streamFrom) {
                mp_log("monsters: player %d stopped simulating room %u; expecting player %d", s_streamFrom, room_id(), s);
                s_streamFrom = s;
                s_roleSince = s_tick;
            } else if (s < 0) {
                adopt_all(s_mirEpoch, 0, 0);
            }
        }
        break;
    }
}

/* ================================================================ dispatch */

static void queue_hit(InHit *q, int *head, int *count, const uint8_t *msg, int from)
{
    InHit *e;
    if (*count == IN_Q) { *head = (*head + 1) % IN_Q; (*count)--; }
    e = &q[(*head + *count) % IN_Q];
    e->h = *(const MonHit *)(msg + sizeof(MonMsgHdr));
    e->from = from;
    e->t = s_tick;
    (*count)++;
}

static void handle(int from, const uint8_t *msg, int len, int echoSide)
{
    const MonMsgHdr *h = (const MonMsgHdr *)msg;
    int me = me_player();
    if (len < (int)sizeof(MonMsgHdr) || h->version != MON_VER) return;
    if (!echoSide) {
        if (h->kind == MK_PRESENCE) {             /* every room: it also says where a player went */
            const MonPresence *p = (const MonPresence *)(msg + sizeof *h);
            if (len >= (int)(sizeof *h + sizeof *p) && from >= 0 && from < MON_PLAYERS && from != me) {
                s_peers[from].rx = s_tick ? s_tick : 1;
                s_peers[from].room = h->room;
                s_peers[from].flags = p->flags;
                s_peers[from].stream = p->stream;
            }
            return;
        }
        if (h->to != MON_NOBODY && h->to != me) return;
        if (h->room != room_id()) {
            /* a hit for a room we left: tell the attacker it was dropped */
            if (h->kind == MK_HIT && len >= (int)(sizeof(MonMsgHdr) + sizeof(MonHit)))
                send_result(from, (const MonHit *)(msg + sizeof *h), MRF_DROPPED, 0, 0);
            return;
        }
    } else {
        from = h->from;   /* echo: authority half = player 0, mirror half = player 1 */
        if (h->kind == MK_PRESENCE) return;
    }
    switch (h->kind) {
    case MK_STATES:
        on_states(echoSide ? 0 : from, msg, len);
        break;
    case MK_GATES:
        if (s_role != ROLE_AUTH || echoSide) on_gates(msg, len);
        break;
    case MK_EVENT:
        if (s_role == ROLE_MIRROR || echoSide) on_event(msg, len);
        break;
    case MK_HIT:
        if (len >= (int)(sizeof(MonMsgHdr) + sizeof(MonHit))) queue_hit(s_inHit, &s_inHitHead, &s_inHitN, msg, from);
        break;
    case MK_ATTACK:
        if (len >= (int)(sizeof(MonMsgHdr) + sizeof(MonHit))) queue_hit(s_inAtk, &s_inAtkHead, &s_inAtkN, msg, from);
        break;
    case MK_RESULT:
        on_result(msg, len);
        break;
    case MK_HANDOFF:
        /* the authority stopped (paused): it no longer streams; role_tick elects the successor now */
        if (!echoSide && len >= (int)(sizeof *h + sizeof(MonHandoff)) && from >= 0 && from < MON_PLAYERS) {
            const MonHandoff *hf = (const MonHandoff *)(msg + sizeof *h);
            s_peers[from].rx = s_tick ? s_tick : 1;
            s_peers[from].room = h->room;
            s_peers[from].flags = (uint8_t)((s_peers[from].flags & ~MPF_AUTH) | MPF_AWAY | (hf->flags & MPF_SPAWNED));
            if (s_role == ROLE_MIRROR && from == s_streamFrom) { s_roleSince = s_tick - SUCCESSION_GRACE; s_lastRx = s_tick - SUCCESSION_GRACE; }
            mp_log("monsters: player %d handed room %u over (epoch %08X)", from, h->room, hf->epoch);
        }
        break;
    case MK_TAME:
        if (len >= (int)(sizeof *h + sizeof(MonTame)) && s_inTameN < IN_Q) {
            InTame *e = &s_inTame[s_inTameN++];
            e->m = *(const MonTame *)(msg + sizeof *h);
            e->from = from;
            e->t = s_tick;
        }
        break;
    case MK_TAME_RESULT:
        if (len >= (int)(sizeof *h + sizeof(MonTameResult))) {
            const MonTameResult *r = (const MonTameResult *)(msg + sizeof *h);
            if (r->roll > 180 && s_tameOkN < 4) s_tameOk[s_tameOkN++] = *r;
            else mp_log("monsters: tame of id %d %s (roll %d)", r->id, r->roll < 0 ? "not possible" : "refused", r->roll);
        }
        break;
    }
}

static void run_queue(InHit *q, int *head, int *count, int (*apply)(const InHit *), int isHits)
{
    int i, n = *count;
    for (i = 0; i < n; i++) {
        InHit e = q[*head];
        *head = (*head + 1) % IN_Q;
        (*count)--;
        if (apply(&e)) continue;
        if (s_tick - e.t > IN_TIMEOUT) {
            if (isHits) send_result(e.from, &e.h, MRF_DROPPED, 0, 0);
            continue;
        }
        q[(*head + *count) % IN_Q] = e;
        (*count)++;
    }
}

/* ================================================================ echo test keys (mode=local) */

static void echo_keys(void)
{
    int f7 = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_F7) & 0x8000);
    int f8 = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_F8) & 0x8000);
    int keys = (f7 ? 1 : 0) | (f8 ? 2 : 0);
    int pressed = keys & ~s_echoKeys;
    s_echoKeys = keys;
    if (s_echoAdoptAt && s_tick >= s_echoAdoptAt) {
        s_echoAdoptAt = 0;
        mp_log("monsters: echo test: adopting the parked monsters back");
        adopt_all(s_epoch, 1, 1);
        return;
    }
    if (!field_ok() || s_role != ROLE_AUTH || s_echoAdoptAt) return;
    if (pressed & 1) {
        /* "the authority left": the real monsters vanish, the 48-unit-right mirrors are adopted */
        uint8_t *gm = gate_mng();
        int i;
        mp_log("monsters: echo test: authority leaves, mirrors adopt (Ctrl+F7)");
        capture_gates(0);                         /* fresh records into s_gateRec through the loopback */
        for (i = 0; i < MON_IDS; i++) {
            Trk *t = &s_trk[i];
            if (!t->actor || t->killSent || !trk_in_slot(i)) { t->actor = NULL; continue; }
            if (t->slot < 10) { AT(uint8_t *, gm, GM_KILL + 8 * t->slot) = NULL; if (AT(uint8_t, gm, GM_COUNT)) AT(uint8_t, gm, GM_COUNT)--; }
            else AT(uint8_t *, gm, GM_GATE0 + 8 * (t->slot - 10)) = NULL;
            if (!actor_gone(t->actor)) ((ActorFn)RF4(MON_RVA_Task_MarkForDestruction))(t->actor);
            t->actor = NULL;
            t->killSent = 0;
        }
        adopt_all(s_mirEpoch, 1, 0);
    } else if (pressed & 2) {
        /* a pause handoff in place and back: real -> parked mirrors -> real again 60 ticks later */
        mp_log("monsters: echo test: demote in place, adopt back in 60 ticks (Ctrl+F8)");
        capture_gates(0);
        demote_all(1);
        s_echoAdoptAt = s_tick + 60;
        set_role_raw(ROLE_MIRROR, "echo test: parked");
    }
}

/* ================================================================ API */

int monsters_install(uint8_t msg_type, int pvp_ok)
{
    int i;
    s_ok = s_okAdopt = s_okPush = s_okTame = 0;
    s_msgType = msg_type;
    if (!pvp_ok) { mp_log("monsters: pvp.c's pair-handler patch is missing; shared monsters disabled"); return 0; }
    for (i = 0; i < (int)(sizeof s_sig / sizeof s_sig[0]); i++) {
        if (memcmp(RF4(s_sig[i].rva), s_sig[i].b, sizeof s_sig[i].b)) {
            mp_log("monsters: %s at +%X has unexpected bytes; shared monsters disabled", s_sig[i].name, s_sig[i].rva);
            return 0;
        }
    }
    if (!hook_call(MON_RVA_PickSite_Revalidate, MON_RVA_Monster_PickClosestVisibleTarget, (void *)pick_target_hook)
        || !hook_call(MON_RVA_PickSite_Acquire, MON_RVA_Monster_PickClosestVisibleTarget, (void *)pick_target_hook)) {
        mp_log("monsters: target-pick call sites not hooked; shared monsters disabled");
        return 0;
    }
    s_okAdopt = 1;
    for (i = 0; i < (int)(sizeof s_sig2 / sizeof s_sig2[0]); i++)
        if (memcmp(RF4(s_sig2[i].rva), s_sig2[i].b, sizeof s_sig2[i].b)) {
            mp_log("monsters: %s at +%X has unexpected bytes; adoption off (a new authority spawns fresh gates)", s_sig2[i].name, s_sig2[i].rva);
            s_okAdopt = 0;
        }
    s_okPush = !memcmp(RF4(s_sigPush.rva), s_sigPush.b, sizeof s_sigPush.b);
    if (!s_okPush) mp_log("monsters: %s at +%X has unexpected bytes; mirrors stay non-solid", s_sigPush.name, s_sigPush.rva);
    s_okTame = s_okAdopt;
    for (i = 0; i < (int)(sizeof s_sigTame / sizeof s_sigTame[0]); i++)
        if (memcmp(RF4(s_sigTame[i].rva), s_sigTame[i].b, sizeof s_sigTame[i].b)) {
            mp_log("monsters: %s at +%X has unexpected bytes; taming mirrors off", s_sigTame[i].name, s_sigTame[i].rva);
            s_okTame = 0;
        }
    if (s_okTame) {
        int h = hook_call(MON_RVA_TameSite_Give, MON_RVA_MonsterTame_Roll, (void *)tame_roll_hook);
        h += hook_call(MON_RVA_TameSite_Throw, MON_RVA_MonsterTame_Roll, (void *)tame_roll_hook);
        h += hook_call(MON_RVA_PetSite, MON_RVA_MonsterFarm_HandlePet, (void *)tame_pet_hook);
        if (h != 3) mp_log("monsters: only %d/3 tame call sites hooked", h);
    }
    pvp_set_monster_hit_cb(mon_pair_cb);
    memset(s_trk, 0, sizeof s_trk);
    memset(s_mir, 0, sizeof s_mir);
    s_ok = 1;
    mp_log("monsters: installed v%d (state %u B, gate %u B; adoption %s, solid mirrors %s, taming %s)", MON_VER,
           (unsigned)sizeof(MonState), (unsigned)sizeof(MonGate), s_okAdopt ? "on" : "off", s_okPush ? "on" : "off",
           s_okTame ? "on" : "off");
    return 1;
}

void monsters_tick(void)
{
    uint16_t room;
    int i, fok;
    if (!s_ok) return;
    s_tick++;
    install_gate_tick();   /* NULL-safe; also during the arrival, so the spawn request is withheld */
    if (!mp_world_ready()) {
        /* title, boot, save loading, first arrival: no actor is touched. Forget everything once
         * (destroy wrappers of any surviving mirror still free their entries). */
        if (s_room || s_role != ROLE_OFF || s_streamFrom >= 0) monsters_world_unloading();
        s_outN = 0;
        return;
    }
    room = room_id();
    if (room != s_room) {
        /* the transition destroyed every actor of the old room; drop our links (destroy wrappers
         * already freed the mirror entries; mark any survivor). An authority says goodbye first, so
         * the players left on the old room adopt at once. */
        if (s_role == ROLE_AUTH && s_room && !s_echo) send_presence_room(s_room, 0);
        mir_remove_all("room changed");
        trk_clear_all(0);
        memset(s_deadGen, 0, sizeof s_deadGen);
        memset(s_gateRec, 0, sizeof s_gateRec);
        s_streamFrom = -1;
        s_stashSel = 0;
        s_spawned = 0;
        s_settle = 0;
        s_echoAdoptAt = 0;
        s_inTameN = s_tameOkN = 0;
        set_role_raw(ROLE_OFF, "room changed");
        s_room = room;
    }
    fok = field_ok();
    if (fok) { s_settle++; s_blip = 0; }
    else if (++s_blip > BLIP_TICKS && s_role != ROLE_OFF) go_off("left the field");

    /* this PC's pause, debounced (menus, scenes) */
    if (party(0) && actor_paused(party(0))) { s_pausedTicks++; s_unpausedTicks = 0; if (s_pausedTicks >= AWAY_ON) s_away = 1; }
    else { s_unpausedTicks++; if (s_unpausedTicks >= AWAY_OFF) { s_away = 0; s_pausedTicks = 0; } }

    puppets_update();
    if (s_echo) echo_keys();

    if (maze_room(room)) { if (s_role != ROLE_OFF) go_off("procedural dungeon floor"); }
    else if (fok) role_tick();
    if (s_role == ROLE_AUTH && s_settle >= SETTLE_TICKS) { rearm_spawner(); s_spawned = 1; }

    /* presence: every PRESENCE_EVERY ticks and on a change (also while paused or fading: the others
     * must not take the room from a player whose world is merely stopped) */
    if (!s_echo && !maze_room(room)) {
        uint8_t f = presence_flags();
        if (f != s_lastPresFlags || s_tick % PRESENCE_EVERY == 0) { send_presence_room(room, f); s_lastPresFlags = f; }
    }

    /* outgoing messages queued inside the hit system */
    while (s_outN) {
        OutMsg *o = &s_out[s_outHead];
        s_outHead = (s_outHead + 1) % OUT_Q;
        s_outN--;
        mp_monster_send(o->reliable, o->b, o->len);
    }

    if (!fok) {
        /* fade, arrival, a scene's transition: keep the role (a short blip must not hand the room
         * away), touch no actor */
    } else if (s_role == ROLE_AUTH) {
        trk_update();
        trk_near_puppets();
        run_queue(s_inHit, &s_inHitHead, &s_inHitN, apply_player_hit, 1);
        run_tames();
        if (mp_map_others() > 0 || s_echo) {
            if (s_tick % SEND_EVERY == 0) capture_and_send(0);
            if (s_tick % GATES_EVERY == 0) capture_gates(0);
        }
        register_hurt_volumes();
    } else {
        s_inHitN = 0;
        s_inTameN = 0;
    }
    if (!fok) {
    } else if (s_role == ROLE_MIRROR || s_echo) {
        mirrors_tick();
        run_queue(s_inAtk, &s_inAtkHead, &s_inAtkN, apply_monster_attack, 0);
        if (s_tameOkN) finish_tames();
        register_mirror_bodies();
    } else {
        s_inAtkN = 0;
        for (i = 0; i < MAX_MIR; i++) if (s_mir[i].actor && !s_mir[i].released) mir_remove(&s_mir[i], "not mirroring");
    }
}

void monsters_on_message(int from_player, const uint8_t *msg, int len)
{
    if (!s_ok || !msg) return;
    handle(from_player, msg, len, 0);
}

void monsters_world_unloading(void)
{
    /* the game tears the task tree down; mirror destroy wrappers still run and free their entries */
    int i;
    if (s_ok && s_role == ROLE_AUTH && s_room && !s_echo) send_presence_room(s_room, 0);   /* goodbye */
    for (i = 0; i < MAX_MIR; i++) if (s_mir[i].actor) s_mir[i].released = 1;
    for (i = 0; i < MON_IDS; i++) { s_trk[i].actor = NULL; s_trk[i].killSent = 0; }
    memset(s_pup, 0, sizeof s_pup);
    memset(s_hurtOf, 0, sizeof s_hurtOf);
    memset(s_gateRec, 0, sizeof s_gateRec);
    s_role = ROLE_OFF;
    s_streamFrom = -1;
    s_stashSel = 0;
    s_settle = 0;
    s_room = 0;
    s_spawned = 0;
    s_echoAdoptAt = 0;
    s_inHitN = s_inAtkN = s_outN = s_inTameN = s_tameOkN = 0;
}

void monsters_forget_player(int player)
{
    int i;
    if (player >= 0 && player < MON_PLAYERS) memset(&s_peers[player], 0, sizeof s_peers[player]);
    if (player == s_streamFrom) { s_lastRx = s_tick - PEER_FRESH; s_roleSince = s_tick - SUCCESSION_GRACE; }   /* adopt now */
    for (i = 0; i < IN_Q; i++) if (s_inHit[i].from == player) s_inHit[i].h.version = 0;   /* dropped when applied */
}

void monsters_set_loot_rule(int killer_only)
{
    if ((killer_only != 0) != (s_killerOnly != 0)) mp_log("monsters: loot rule = %s", killer_only ? "killer only" : "everyone on the map");
    s_killerOnly = killer_only != 0;
}

void monsters_local_echo(int on, int32_t dx_q12)
{
    on = on ? 1 : 0;
    if (on != s_echo) {
        mp_log("monsters: local echo %s", on ? "on" : "off");
        if (!on) { mir_remove_all("echo off"); s_streamFrom = -1; }
    }
    s_echo = on;
    s_echoDx = dx_q12;
}
