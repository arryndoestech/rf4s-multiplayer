/* monsters.c: shared field/dungeon monsters (v2). See monsters.h, DESIGN.md and DESIGN.md.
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
#include <stdio.h>      /* bossaggro: snprintf (log names) */
#include "rf4s.h"
#include "patch.h"
#include "puppet.h"
#include "monsters.h"
#include "monspawn.h"
#include "scenefight.h"
#include "bossform.h"
#include "charmodel.h"
#include "adaptdelay.h"
#include "options.h"
#include "hpscale.h"
#include "lvlscale.h"   /* lvlscale: the level scaling arithmetic */
#include "bossaggro.h"   /* bossaggro: the threat split's choice */
#include "stats.h"
#include "netguard.h"   /* secgame: item ids, clip times, rate-limited logs of received messages */

/* pvp.c (export, see DESIGN.md section 7): the pair-handler callback. The callback returns
 * 0 = not mine (pvp.c calls the original handler), 1 = handled and counted (return 0 to the game:
 * ring entry + "connected" bit), 2 = handled and rejected (return 1: nothing recorded). */
typedef int (__fastcall *MonPairCb)(void *atk_vol, void *target_vol);
extern void pvp_set_monster_hit_cb(MonPairCb cb);
typedef void (__fastcall *MonNumberCb)(void *actor, int value, int x, int y, char kind, char a6, uint8_t a7);
extern void pvp_set_number_cb(MonNumberCb cb);

/* companions.c (v7): the live companion puppet of puppet slot `peer` (1..3) in companion slot `slot`
 * (CSLOT_PARTY1 / CSLOT_PARTY2 = that player's g_playerActor[1] / [2]), NULL when there is none or it
 * is being despawned. Until companions.c exports it, the fallback below links instead and remote
 * companions stay untargetable (the same /alternatename pattern companions.c uses for npcs.c). */
void *companions_actor(int peer, int slot);
void *monsters_companions_actor_fallback(int peer, int slot) { (void)peer; (void)slot; return NULL; }
#pragma comment(linker, "/alternatename:companions_actor=monsters_companions_actor_fallback")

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
#define MON_RVA_Player_HitCb_TrackInteract        0x1675B0  /* player interact volume +0x98: records ActorInner +1280 (give/brush target) */
#define MON_RVA_TameSite_Give                     0x166E0F  /* E8 -> Roll in Player_TickFieldInteraction (give in hand) */
#define MON_RVA_TameSite_Throw                    0xA43DB   /* E8 -> Roll in Combat_IsImmuneToHit (thrown food) */
#define MON_RVA_PetSite                           0x174EBD  /* E8 -> HandlePet in Player_TickBrushOrShearPet */
#define MON_RVA_Actor_PostTickEnvironmental       0xA0530   /* Actor_AllocTask's default task +0x40 */
/* v3: maze floors */
#define MON_RVA_g_currentBossState        0xE95CF0  /* -> "dung" task work (208 B), NULL outside the maze */
#define MON_RVA_g_dungeonMode             0xE95CF8  /* u16 g_currentBossState_modeFlag (Dungeon_BeginArea) */
#define MON_RVA_g_mmixRandomState         0xE980A8  /* u64 gameplay LCG */
#define MON_RVA_g_calendarDailyRandomSeed 0xE94F98  /* u32, host-only synced region "daily_seed" */
#define MON_RVA_g_eventActorMng           0xE98E08  /* -> mng: +32 + 40*i actor*, +1280 u32 count */
#define MON_RVA_Dungeon_GenerateLayout            0x17B750  /* (dung work) -> u16; LCG at work +144 */
#define MON_RVA_GenSite_Init                      0x17B4A5  /* E8 in Dungeon_SpawnTaskAndInitForArea (first floor) */
#define MON_RVA_GenSite_NextFloor                 0x1409D0  /* E8 in Scene_FinalizeMajorTransition (victory portal) */
#define MON_RVA_Dungeon_BeginArea                 0x17AED0  /* (area) -> 442; test warp only */
#define MON_RVA_Actor_BeginHoleFallWarp           0xAAB40   /* (player, room, x, y, facing); test warp only */
/* v3: bosses */
#define MON_RVA_Boss_BeginDefeatSequence          0xA8020   /* (actor): defeat anim, BGM stop, explosion tick -> cleanup */
/* v4: defeats, grabs, visuals, thrown food */
#define MON_RVA_DefeatSite_Dispatch               0xA76F6   /* E9 -> Boss_BeginDefeatSequence in Actor_OnHitDispatchKnockbackOrDefeat */
#define MON_RVA_DefeatSite_Knockdown              0xA7F01   /* E9 -> Boss_BeginDefeatSequence in Actor_TickKnockdownRecover */
#define MON_RVA_Monster_TickBossDefeatExplosion   0xA8790   /* the explosion tick Boss_BeginDefeatSequence installs */
#define MON_RVA_Actor_TickGrabSlamAndThrow        0x161E10  /* grabber tick: +264 = the grabbed actor, +460 14/15/16 */
#define MON_RVA_Actor_TickWhileCarriedByMount     0xAA1C0   /* carried victim's tick: follows +272 while its +460 is 17/18 */
#define MON_RVA_Boss_TickProgressive              0x162750  /* 205/206 post-tick: AI ctx +184 phase -> model +400 */
#define MON_RVA_PostTick_BoneParts                0x8EB50   /* 222 post-tick: 14 mesh-mask bits (byte table +0x4BB790) */
#define MON_RVA_PostTick_MultiPartTint            0x94DC0   /* 246..248 post-tick: four RGB tints in model floats */
#define MON_RVA_PostTick_FlyingCreature           0x92520   /* 237 post-tick: altitude scale, wing-flap sound */
#define MON_RVA_PostTick_MotionFlag               0x162B50  /* 164/165/249 post-tick: model +396 = moving */
#define MON_RVA_BoneTable                         0x4BB790  /* u8[14] mesh indices of the 222 parts */
#define MON_RVA_N3DAnim_RefreshTime               0x3C5F40  /* (anim object +56) */
#define MON_RVA_InventorySlot_DecCharges          0x46170   /* (u16 *payload, 1): a thrown multi-use item's charge */
/* v5: status-condition icons on mirrors, thrown items' own effect on the authority */
#define MON_RVA_Actor_TickStatusConditionIcon     0xA5440   /* Actor_TickStatusConditionDamageAndIcon: its icon part is status_icon() */
#define MON_RVA_StatusIcon_SpawnArgs              0xA54B5   /* mov [rsp+40h], 8C6h: the icon sheet id 2246 */
#define MON_RVA_Sprite_SpawnFromItemId            0x2441E0  /* (parent task, u32 args[5], kind) -> widget */
#define MON_RVA_Widget_SetPosition                0x2448F0  /* (widget, x, y) */
#define MON_RVA_Game_IsPlayerCameraTickActive     0x9CDD0   /* () -> u16 */
#define MON_RVA_Actor_IsKnockoutPose              0xA6BB0   /* Actor_IsKnockoutPoseOrAnimId13Or25(actor) -> u16 (tick or +460) */
#define MON_RVA_g_sinCosTableQ12                  0x4D5950  /* i16 table: the icon's bob */
#define MON_RVA_Item_UseOnActor                   0xB4150   /* (victim, item actor) -> u16 0 / 1 / 2 (2: no tame roll) */
#define MON_RVA_Npc_IsBusyOrInaccessible          0xA6AB0   /* (actor) -> u16: hurt, knockdown, airborne, carried, dying ticks */
#define MON_RVA_MonsterTame_TickReaction          0x15E8A0  /* MonsterTame_TickReactionAndFinalize (a tame reaction running) */
#define MON_RVA_Actor_TickFallingDeathAnim        0xA9F60
#define MON_RVA_GiveSite_UseItem                  0x166DCE  /* v7: E8 -> Item_UseOnActor in Player_TickFieldInteraction (give in hand) */
/* v8 */
#define MON_RVA_Action_TriggerActor               0xB5520   /* (task, kind, x, y): Action_TriggerAttacker with payload {x, y, 0...} */
#define MON_RVA_Actor_IsInBusyOrStunnedState      0xA6CE0   /* (actor) -> bool: knockdown, airborne, carried, thrown ... ticks */
#define MON_RVA_Combat_ComputeDamage              0x95A70   /* (actor, AttackInfo, weapon 0, reverse 0) -> Q12 damage */
#define MON_RVA_Actor_DecrementHP                 0xB1C60   /* (actor, amount) */
#define MON_RVA_DamageNumber_SpawnWithStyle       0xB5790   /* (actor, value, x, y, style) */
#define MON_RVA_Combat_GetStatusProcMask          0x961B0   /* (victim, AttackInfo) -> u16 rolled conditions (bits 0..6) */
#define MON_RVA_Sfx_FindOrPreemptVoice            0x3BEB20  /* () -> voice */
#define MON_RVA_Sfx_PlayById                      0x19B6F0  /* (id, voice) */
#define MON_RVA_Actor_BeginFaintOrDeathSequence   0xA71E0   /* (actor, 0): the grab tick's throw */
#define MON_RVA_Combat_ApplyAttackEntry           0xB1F30   /* (player, rf3ParamSkillData row): skill XP (+ the row's RP cost) */
#define MON_RVA_ProcSite_ApplyDamage              0xA2465   /* E8 -> Combat_GetStatusProcMask in Combat_ApplyDamageAndEffects */
#define MON_RVA_Op42_ActionSite                   0xAC90D   /* E8 -> Action_TriggerAttacker in AnimEvent_Op42_TriggerActionAtActorPos */
/* v10: boss form changes on mirrors (bossform.h) */
#define MON_RVA_Char_GetTemplate                  0x1C63B0  /* (char) -> CharTemplate_t* (rf3NpcParam row) */
#define MON_RVA_Actor_RecomputeAllStats           0xAD440   /* (actor, template): stats, scale, body radius, model / anim ids */
#define MON_RVA_Actor_SpawnCharChangeTask         0xA6900   /* Actor_SpawnCharacterChangeTransformTask(actor, 0): the model of actor +0x220 is
                                                                attached 2 frames later (CharChangeTask_TickDelayedAttachAndCleanup +0xA69F0) */
#define SE_TRANSFORM   0x1002296u /* the form-change sound of ScriptedAction00/02/11 */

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
    { MON_RVA_Player_HitCb_TrackInteract,       {0x48,0x89,0x5C,0x24,0x08,0x57,0x48,0x83,0xEC,0x20}, "Player_HitCb_TrackNearestInteractTarget" },
};
/* v3: a mismatch disables maze sharing (s_okMaze) / boss sharing (s_okBoss) / the test warp */
static const struct { uint32_t rva; uint8_t b[10]; const char *name; } s_sigMaze =
    { MON_RVA_Dungeon_GenerateLayout,           {0x4C,0x8B,0xDC,0x53,0x41,0x54,0x48,0x81,0xEC,0x88}, "Dungeon_GenerateLayoutAndSelectBoss" };
static const struct { uint32_t rva; uint8_t b[10]; const char *name; } s_sigBoss =
    { MON_RVA_Boss_BeginDefeatSequence,         {0x40,0x53,0x56,0x57,0x48,0x83,0xEC,0x20,0x48,0x8B}, "Boss_BeginDefeatSequence" };
/* v4: a mismatch disables only the feature that needs it (defeat routing, grabs, species visuals) */
static const struct { uint32_t rva; uint8_t b[10]; const char *name; } s_sigV4[] = {
    { MON_RVA_Monster_TickBossDefeatExplosion,  {0x40,0x56,0x48,0x83,0xEC,0x50,0x8B,0x51,0x08,0x48}, "Monster_TickBossDefeatExplosionSequence" },
    { MON_RVA_Actor_TickGrabSlamAndThrow,       {0x48,0x89,0x6C,0x24,0x20,0x56,0x48,0x81,0xEC,0xA0}, "Actor_TickGrabSlamAndThrow" },
    { MON_RVA_Actor_TickWhileCarriedByMount,    {0x48,0x83,0xEC,0x38,0x48,0x8B,0x91,0x10,0x01,0x00}, "Actor_TickWhileCarriedByMount" },
    { MON_RVA_Boss_TickProgressive,             {0x48,0x89,0x5C,0x24,0x08,0x57,0x48,0x83,0xEC,0x20}, "Boss_TickProgressiveDamageOrDeathSequenceWithSfx" },
    { MON_RVA_PostTick_BoneParts,               {0x48,0x89,0x5C,0x24,0x08,0x57,0x48,0x83,0xEC,0x20}, "PostTick_BoneParts (sub +0x8EB50)" },
    { MON_RVA_PostTick_MultiPartTint,           {0x48,0x89,0x5C,0x24,0x10,0x57,0x48,0x81,0xEC,0xE0}, "Actor_TickMultiPartCreature_EaseFour4PartRgb..." },
    { MON_RVA_PostTick_FlyingCreature,          {0x48,0x89,0x5C,0x24,0x08,0x57,0x48,0x83,0xEC,0x20}, "Actor_TickFlyingCreature_AltitudeTint..." },
    { MON_RVA_PostTick_MotionFlag,              {0x40,0x53,0x48,0x83,0xEC,0x20,0x48,0x8B,0xD9,0xE8}, "Actor_PostTickEnvAndSetSpriteMotionFlagFromVelocityX" },
    { MON_RVA_N3DAnim_RefreshTime,              {0x40,0x53,0x48,0x83,0xEC,0x20,0xF3,0x0F,0x10,0x51}, "N3DAnimationObject_RefreshCurrentTimeFromVtable" },
    { MON_RVA_InventorySlot_DecCharges,         {0x48,0x89,0x5C,0x24,0x08,0x0F,0xB6,0xDA,0x4C,0x8B}, "InventorySlot_ShiftAndDecChargesU5" },
};
/* v5: [0..5] status icons (s_okIcon), [6..9] thrown items' effect (s_okItem) */
static const struct { uint32_t rva; uint8_t b[10]; const char *name; } s_sigV5[] = {
    { MON_RVA_Actor_TickStatusConditionIcon,    {0x48,0x89,0x5C,0x24,0x20,0x57,0x48,0x83,0xEC,0x60}, "Actor_TickStatusConditionDamageAndIcon" },
    { MON_RVA_Sprite_SpawnFromItemId,           {0x48,0x89,0x74,0x24,0x10,0x57,0x48,0x83,0xEC,0x20}, "Sprite_SpawnFromItemId" },
    { MON_RVA_Widget_SetPosition,               {0x48,0x85,0xC9,0x74,0x64,0x39,0x51,0x18,0x74,0x2C}, "Widget_SetPosition" },
    { MON_RVA_Game_IsPlayerCameraTickActive,    {0xF7,0x05,0x92,0x81,0xDF,0x00,0x00,0x10,0x00,0x00}, "Game_IsPlayerCameraTickActive" },
    { MON_RVA_StatusIcon_SpawnArgs,             {0xC7,0x44,0x24,0x40,0xC6,0x08,0x00,0x00,0xF3,0x0F}, "Actor_TickStatusConditionDamageAndIcon icon id" },
    { MON_RVA_Actor_IsKnockoutPose,             {0x48,0x8B,0x01,0x48,0x8D,0x15,0xD6,0x30,0x00,0x00}, "Actor_IsKnockoutPoseOrAnimId13Or25" },
    { MON_RVA_Item_UseOnActor,                  {0x48,0x89,0x5C,0x24,0x18,0x55,0x56,0x57,0x41,0x54}, "Item_UseOnActor" },
    { MON_RVA_Npc_IsBusyOrInaccessible,         {0x48,0x8B,0x01,0x48,0x8B,0x48,0x38,0x48,0x8D,0x05}, "Npc_IsBusyOrInaccessible" },
    { MON_RVA_MonsterTame_TickReaction,         {0x40,0x53,0x48,0x83,0xEC,0x20,0x8B,0x91,0x58,0x01}, "MonsterTame_TickReactionAndFinalize" },
    { MON_RVA_Actor_TickFallingDeathAnim,       {0x40,0x53,0x48,0x83,0xEC,0x20,0x8B,0x91,0x58,0x01}, "Actor_TickFallingDeathAnim" },
};
/* v8: [0] effect grabs (s_okEffGrab), [0..8] the grab hold (s_okHold, also needs s_okGrab), [5, 9] status-skill XP */
static const struct { uint32_t rva; uint8_t b[10]; const char *name; } s_sigV8[] = {
    { MON_RVA_Action_TriggerActor,              {0x48,0x89,0x5C,0x24,0x10,0x48,0x89,0x6C,0x24,0x18}, "Action_TriggerActor" },
    { MON_RVA_Actor_IsInBusyOrStunnedState,     {0x40,0x53,0x48,0x83,0xEC,0x20,0x48,0x8B,0x01,0x48}, "Actor_IsInBusyOrStunnedState" },
    { MON_RVA_Combat_ComputeDamage,             {0x44,0x88,0x4C,0x24,0x20,0x53,0x55,0x56,0x57,0x41}, "Combat_ComputeDamage" },
    { MON_RVA_Actor_DecrementHP,                {0x48,0x8B,0x81,0x30,0x01,0x00,0x00,0x48,0x85,0xC0}, "Actor_DecrementHP" },
    { MON_RVA_DamageNumber_SpawnWithStyle,      {0x48,0x83,0xEC,0x48,0x45,0x33,0xD2,0x4C,0x8B,0xD9}, "DamageNumber_SpawnWithStyle" },
    { MON_RVA_Combat_GetStatusProcMask,         {0x4C,0x8B,0xDC,0x53,0x56,0x57,0x48,0x83,0xEC,0x50}, "Combat_GetStatusProcMask" },
    { MON_RVA_Sfx_FindOrPreemptVoice,           {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x6C,0x24,0x10}, "Sfx_FindOrPreemptVoice" },
    { MON_RVA_Sfx_PlayById,                     {0x48,0x89,0x5C,0x24,0x18,0x57,0x48,0x83,0xEC,0x30}, "Sfx_PlayById" },
    { MON_RVA_Actor_BeginFaintOrDeathSequence,  {0x48,0x85,0xC9,0x0F,0x84,0x3A,0x02,0x00,0x00,0x48}, "Actor_BeginFaintOrDeathSequence" },
    { MON_RVA_Combat_ApplyAttackEntry,          {0x48,0x89,0x5C,0x24,0x20,0x57,0x48,0x83,0xEC,0x20}, "Combat_ApplyAttackEntry" },
};
/* v10: a mismatch disables form changes on mirrors (s_okForm): the mirror keeps its first form */
static const struct { uint32_t rva; uint8_t b[10]; const char *name; } s_sigForm[] = {
    { MON_RVA_Char_GetTemplate,                 {0x48,0x89,0x5C,0x24,0x10,0x56,0x48,0x83,0xEC,0x20}, "Char_GetTemplate" },
    { MON_RVA_Actor_RecomputeAllStats,          {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x6C,0x24,0x10}, "Actor_RecomputeAllStats" },
    { MON_RVA_Actor_SpawnCharChangeTask,        {0x48,0x89,0x5C,0x24,0x08,0x57,0x48,0x83,0xEC,0x20}, "Actor_SpawnCharacterChangeTransformTask" },
};
static const struct { uint32_t rva; uint8_t b[10]; const char *name; } s_sigWarp[] = {
    { MON_RVA_Dungeon_BeginArea,                {0x66,0x89,0x0D,0x21,0xAE,0xD1,0x00,0x33,0xC9,0x38}, "Dungeon_BeginArea" },
    { MON_RVA_Actor_BeginHoleFallWarp,          {0x40,0x53,0x48,0x83,0xEC,0x20,0xF6,0x41,0x10,0x01}, "Actor_BeginHoleFallWarp" },
};

/* ---------------------------------------------------------------- struct offsets */
/* gate_mng work */
#define GM_GATE0        0x00
#define GM_KILL         0x10      /* 10 x Actor_t* */
#define GM_CURSOR       0x60      /* u8 */
#define GM_COUNT        0x61      /* u8 */
#define GM_SELECTOR     0x62      /* u16 */
#define GM_DELAY        0x64      /* u32 countdown: while non-zero the tick calls ProcDungeon_SpawnRoomContentsByCellType
                                     (maze spawn), and MonsterGate_TickSpawnUntilClearedThenSetFlag keeps doors shut */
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

/* hit volume / AttackInfo (448 bytes, DESIGN.md 1.1) */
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
#define A_HEAD_H       0x0AC      /* u16 head height (the status icon sits above it) */
#define A_AILMENTS     0x0B4      /* u32 +180: status conditions 0x01 poison .. 0x40 faint (Combat_ApplyDamageAndEffects ORs them in) */
#define A_ICON_DX      0x0CC      /* i32 x, +0xD0 i32 y: added to the status icon's screen position */
#define A_ICON_DY      0x0D0
#define A_BODY_VOL     0x0E8
#define A_ATTACK_VOL   0x0F0
#define A_HELD         0x108
#define A_LAST_VICTIM  0x118      /* +280, attacker side, written by Combat_ResolveHit */
#define A_LAST_ATTACKER 0x120     /* +288, defender side */
#define A_AI_CTX       0x128      /* +296 MonsterScriptCtx_t* (back pointer, ctx +0 = actor) */
#define A_STATS        0x130
#define A_IFRAMES      0x0A4      /* u16 +164: Combat_ResolveHit rejects while non-zero */
#define A_CARRIER      0x110      /* +272: the actor carrying this one (Actor_OnGrabbedByMount) */
#define A_ITEM_REC     0x17C      /* +380: a thrown item actor's item record (u16 id | charges, +4 level), 28 bytes */
#define A_ICON         0x150      /* +336 SpriteWidget_t*: the status-condition icon (NULL = none) */
#define A_ANIM_ORD     0x1CC      /* +460: also the action state (Boss_BeginDefeatSequence 13, grabs 14..18) */
#define A_ANIM_ID      0x1D0
#define A_ICON_LIFT    0x20C      /* i32: subtracted from the status icon's screen y */
#define A_EVENT_SLOT   0x1E6      /* i16 +486: Actor_SpawnByCharId's a3; >= 0 for event-spawned actors (their
                                     defeat is the event's; Combat_ResolveHit then requires a player-side attacker) */
#define A_CONTROL      0x238      /* 0x20 untouchable, 0x40 skip range cull, 0x800000 running,
                                     0x20000000 outside the camera range, 0x40000000 dying/map changed */
#define A_MISC         0x23C      /* 0x4 culled this frame, 0x10000 damage boost */
#define A_ICON_HOLD    0x234      /* bits 8..9: frames the status icon stays hidden (counted down by its tick) */
#define A_SIGNAL       0x250      /* +0xD8 i32 < 0: the status icon is drawn at depth 35 */
#define ACTOR_BYTES    600
/* PlayerStats_t (608 bytes) */
#define S_HP           0
#define S_HP_MAX       8
#define S_BASE_HP      0x1A4      /* hpscale: base HP (BaseStatRec_t +4); Actor_LoadBaseStatsFromTemplate +0xAF98B: +8 = it */
#define S_CRIT         72
#define S_AI_SCRIPT    84         /* u32 AIBN script id, -1 = none (Actor_SpawnFromSpawnDescriptor's test) */
#define S_STATUS       172        /* 0x20 invulnerable (Combat_ResolveHit rejects hits with base >= 0) */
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
/* sprite widget (Sprite_SpawnFromItemId's 104-byte work) */
#define W_NODE         0x08
#define W_FRAME        0x14       /* u32 requested frame: the status icon's condition index 0..6 */
#define W_DEPTH        0x20       /* float */
#define W_FLAGS        0x44       /* 4 = release (obj_task removes itself) */
/* model */
#define N_FLAGS        0x008
#define M_RATE         384
#define M_TIME         392
#define M_FLAG_LOOP    0x4

/* "dung" task work (g_currentBossState, 208 B; Dungeon_SpawnTaskAndInitForArea +0x17B070) */
#define DW_GRID        0          /* 14 x 10 cells, u8: low nibble type, high nibble door bits 0x10 up 0x20 down 0x40 left 0x80 right */
#define DW_GRID_BYTES  140
#define DW_LCG         144        /* u64 layout LCG (Dungeon_GenerateLayoutAndSelectBoss) */
#define DW_SEED        152        /* u64 the run's seed (written once at init, never by the generator) */
#define DW_ROOMS       160        /* u32 room count, Q12 */
#define DW_GROW        164        /* u32: lo16 growth, hi16 floors left */
#define DW_FLOOR       168        /* u16 floor index */
#define DW_NEXT        170        /* u16 set by the victory portal: the next arrival generates a new floor */
#define DW_CELL_X      172        /* u16 current cell column */
#define DW_CELL_Y      174        /* u16 current cell row */
#define DW_LEVEL       176        /* u32: lo16 base level, hi16 final boss */
#define CELL_DONE(t)   ((t) == 1 || (t) == 4)   /* Dungeon_MarkCurrentCellPopulated results */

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
typedef uint16_t(__fastcall *GenFn)(uint8_t *dw);
typedef int64_t (__fastcall *BeginAreaFn)(int16_t area);
typedef void    (__fastcall *HoleWarpFn)(void *actor, int16_t room, int16_t x, int16_t y, uint16_t facing);
typedef int64_t (__fastcall *DefeatFn)(void *actor);
typedef void    (__fastcall *DecChargesFn)(uint16_t *payload, uint32_t n);
typedef void    (__fastcall *AnimRefreshFn)(void *obj);
typedef void    (__fastcall *VCall1Fn)(void *obj);
typedef void    (__fastcall *VCall2Fn)(void *obj, void *arg);
typedef uint8_t*(__fastcall *SpriteSpawnFn)(void *parent, uint32_t *args, uint8_t kind);
typedef void    (__fastcall *WidgetPosFn)(void *widget, int x, int y);
typedef uint16_t(__fastcall *U16Fn)(void);
typedef uint16_t(__fastcall *ActorU16Fn)(void *actor);
typedef uint16_t(__fastcall *ItemUseFn)(void *victim, void *item);
typedef int64_t (__fastcall *TriggerActorFn)(void *task, uint16_t kind, int x, int y);
typedef int64_t (__fastcall *BoolActorFn)(void *actor);
typedef int     (__fastcall *ComputeDmgFn)(void *actor, void *ai, int weapon, char reverse);
typedef void    (__fastcall *DecHpFn)(void *actor, int amount);
typedef void    (__fastcall *DmgNumStyleFn)(void *actor, int value, int x, int y, int16_t style);
typedef int64_t (__fastcall *ProcMaskFn)(void *victim, void *ai);
typedef void   *(__fastcall *VoiceFn)(void);
typedef void   *(__fastcall *SfxIdFn)(uint32_t id, void *voice);
typedef void    (__fastcall *FaintFn)(void *actor, int64_t a2);
typedef void    (__fastcall *AttackEntryFn)(void *actor, uint16_t row);
typedef uint8_t*(__fastcall *TemplateFn)(uint32_t chr);
typedef void    (__fastcall *RecomputeFn)(void *actor, void *tpl);
typedef int64_t (__fastcall *CharChangeFn)(void *actor, int chr);

/* ---------------------------------------------------------------- tuning */
#define SEND_EVERY     2          /* authority ticks between state messages (30 Hz) */
#define GATES_EVERY    30         /* authority ticks between gate records */
#define PRESENCE_EVERY 15         /* ticks between presence messages */
#define PEER_FRESH     45         /* a peer's presence / a stream counts this many ticks */
#define INTERP_DELAY   6          /* start: mirrors render this many authority ticks behind the newest state (adaptdelay.h) */
#define DELAY_LO       (SEND_EVERY + 0.5)
#define DELAY_HI       15.0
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
#define MAX_MIR        32         /* mirror entries (16 live + the killed ones waiting for their destroy: a
                                     pack of 10 dies, the next wave spawns before the countdowns end) */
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
    int8_t   slot;             /* game slot: 0..9 kill list, 10/11 gate slot 0/1, -1 boss (no slot) */
    uint8_t  boss;             /* v3: id 12..15, lifetime from the destroy wrapper (boss_destroy) */
    uint8_t  gone;             /* v3, boss: its destroy ran (never dereference it again) */
    uint8_t  adopted;          /* this boss was already fighting here when this PC took authority */
    uint16_t chr;
    uint32_t spawnTick;
    int32_t  hp, x, y;         /* cached each tick (used after the actor is gone) */
    uint16_t evFlags;          /* v4: MEF_* for its KILL */
    uint8_t  grabbing;         /* v4: a grab of a puppet was forwarded (until the grab tick ends) */
    uint8_t  visSent;          /* v4: MK_VIS carried this id at least once */
    MonVis   visLast;          /* v4: last MonVis sent */
    uint32_t visAt;            /* v4: s_tick of that send */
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
    uint8_t   boss;            /* v3: a boss mirror (id 12..15) */
    uint8_t   bound;           /* v3: this PC's own (event) boss demoted in place: removal makes it real again */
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
    /* v4 */
    MonVis    vis;             /* newest species visual state (vis.flags 0 = none) */
    uint8_t   visPhase;        /* phase last applied (sound on a step) */
    uint8_t   carryHold;       /* a carry grab landed on my player: keep action state 17 until the stream says 17/18 */
    uint32_t  carryUntil;
    float     prevTime;        /* model time last tick (wing-flap sound) */
    int32_t   prevX, prevY;    /* position last tick (motion flag) */
    uint8_t   sceneDrive;      /* bound scene copy: a scene of this PC's own drives it now (scene_drive) */
    /* v10 */
    uint8_t   formChanged;     /* the actor changed form here (mir_form_change): its parked AI script is the old form's */
    uint8_t  *modelSeen;       /* actor +0x20 when the clip was last applied (a new model needs the clip again) */
    /* hpscale */
    uint8_t   natSaved;
    int32_t   natExtra;        /* the actor's own stats +8 minus +0x1A4 (its HP bonuses) before the stream wrote +8 */
} Mir;

typedef struct { MonHit h; int from; uint32_t t; } InHit;
typedef struct { MonTame m; int from; uint32_t t; } InTame;
typedef struct { MonItem m; int from; uint32_t t; } InItem;
typedef struct { int len; uint8_t b[sizeof(MonMsgHdr) + sizeof(MonHit)]; int reliable; } OutMsg;
/* spRoom/spPlace: the place this peer last reported MPF_SPAWNED on. Sticky through its goodbye (a
 * presence with flags 0), which used to wipe the bit just before the successor adopted: a room whose
 * monsters were all killed then looked unspawned, and the adopter spawned it again (2026-10-21). */
/* since: s_tick of this peer's first presence on its current room/place (handoffs wait for it) */
/* busy (v9): MonPresence.busy, the room-clear count the peer's doors see (from an authority) */
typedef struct { uint32_t rx; uint16_t room; uint8_t flags, stream; uint32_t place; uint8_t cell; uint16_t spRoom; uint32_t spPlace; uint32_t since; uint8_t busy; } Peer;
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
#define HANDOFF_SETTLED 180   /* ticks a successor must have been on the place before a pause handoff */
/* v9: the place stays with the PC of a one-PC scene and its fight (scene_hold, MK_WANT) */
#define WANT_EVERY     60         /* ticks between a mirror's MK_WANT while its scene's fight lives */
static int       s_askAdopt;          /* MIRROR: the authority handed the place over on our MK_WANT */
static uint32_t  s_askEpoch;          /* ... its epoch (MonHandoff.epoch) */
static uint32_t  s_wantAt;            /* s_tick of the last MK_WANT sent (0 = none on this place) */
static uint32_t  s_holdLogAt;         /* s_tick of the last "kept: a scene runs here" log line */
static uint8_t   s_lastBusyNz = 0xFF; /* MonPresence.busy != 0 last sent (presence goes out on a change) */
static uint32_t  s_echoAdoptAt;       /* echo Ctrl+F8: adopt the parked monsters at this tick */
static int       s_echoKeys;

static Trk       s_trk[MON_IDS];
typedef struct { const void *actor; const void *task; uint32_t chr; uint8_t mode; } BossDropRule;
static BossDropRule s_bossDropRules[MON_IDS + MAX_MIR];
static int s_bossDropOverflowLogged;
static Mir       s_mir[MAX_MIR];
static struct { uint8_t gen, valid; } s_deadGen[MON_IDS];   /* mirror side: killed ids (late states ignored) */
static int       s_streamFrom = -1;   /* player index whose states we mirror */
static uint32_t  s_newest;            /* newest authority stamp */
static double    s_play;
static int       s_playValid;
static AdaptDelay s_ad;           /* how far behind the authority's newest state the mirrors play */
static uint32_t  s_lastRx;            /* s_tick of the last state message from s_streamFrom */
static GateRec   s_gateRec[2];        /* newest gate records (ids 10/11) */

static OutMsg    s_out[OUT_Q];  static int s_outHead, s_outN;
static InHit     s_inHit[IN_Q]; static int s_inHitHead, s_inHitN;    /* authority: players' hits */
static InHit     s_inAtk[IN_Q]; static int s_inAtkHead, s_inAtkN;    /* victim: monster attacks */
static InTame    s_inTame[IN_Q]; static int s_inTameN;               /* authority: tame attempts */
static InItem    s_inItem[IN_Q]; static int s_inItemN;               /* authority: thrown items (v5) */
static MonTameResult s_tameOk[4]; static int s_tameOkN;              /* giver: successful tames to finish */

/* Remote bodies the authority's monsters can target and hit, by index 1..RB_N: 1..3 = the player
 * puppet of puppet slot i, 4..9 (v7) = the companion puppets of slot rb_peer(i), party slot
 * rb_target(i) (companions.c; same ch0 hurt volume, same notice law, same forwarding). */
#define RB_N           (PUPPET_MAX_PEERS * 3)
static int rb_peer(int i)   { return i <= PUPPET_MAX_PEERS ? i : (i - PUPPET_MAX_PEERS - 1) / 2 + 1; }
static int rb_target(int i) { return i <= PUPPET_MAX_PEERS ? 0 : 1 + (i - PUPPET_MAX_PEERS - 1) % 2; }   /* MonHit.target */
static uint8_t  *s_pup[RB_N + 1];      /* remote bodies seen last tick (index above) */
static int32_t   s_pupX[RB_N + 1], s_pupY[RB_N + 1];
static uint8_t   s_pupMoving[RB_N + 1];
static __declspec(align(16)) uint8_t s_hurt[RB_N + 1][VOL_BYTES];   /* their ch0 hurt volumes */
static uint8_t  *s_hurtOf[RB_N + 1];   /* body the volume was built for */
static __declspec(align(16)) uint8_t s_atk[VOL_BYTES];
static __declspec(align(16)) uint8_t s_acc[272];
static uint32_t  s_serial = 0x4D4F4E00;

/* v3: places and the maze */
static int       s_okMaze, s_okBoss, s_okWarp;
static uint32_t  s_place;             /* place key of s_room */
static int       s_mazeHold;          /* maze: keep gate_mng +100 up (doors shut, no early "room clear") */
static int       s_placeStream;       /* a state message for this place arrived since the place began */
typedef struct { MonMazeRun r; uint8_t sendPending; } RunEnt;
#define RUNS     16
static struct { uint16_t mode, run; } s_curRun;                       /* v4: the run this PC is on (run 0 = none) */
static struct { uint16_t mode, run; uint32_t rx; } s_peerRun[MON_PLAYERS];   /* v4: from MsgPlace.in_* */
#define PEER_RUN_FRESH 200
static RunEnt    s_runs[RUNS];
static uint32_t  s_placeSentAt, s_placeSent = 0xFFFFFFFFu;
static uint16_t  s_placeSentRoom;
static uint8_t   s_cellSent;          /* cell byte (0x80 | type) in the last MsgPlace */
static uint16_t  s_runSent;           /* v4: in_run in the last MsgPlace */
static int       s_runCursor;
static uint32_t  s_genCount;          /* floors generated through our wrapper (log) */
/* v3: bosses */
typedef struct { uint8_t *actor; DestroyFn orig; } BossWrap;
#define BOSS_WRAPS 8
static BossWrap  s_bwrap[BOSS_WRAPS];  /* authority bosses' destroy wrappers; kept until the destroy runs */
typedef struct { int have; uint32_t epoch, stamp, since; MonState s; } BossPend;
#define BOSS_BIND_WAIT 120     /* ticks a streamed boss waits for this PC's own event boss before a plain mirror is shown */
static BossPend  s_bossPend[MON_IDS - MON_BOSS_ID0];   /* mirror: streamed bosses with no local actor yet */
static uint16_t  s_bossKilled[8]; static int s_bossKilledN;   /* mirror: chars the authority killed on this place */
static uint8_t  *s_bossDefeated[8]; static int s_bossDefeatedN; /* local bosses we already sent into their defeat */
static int       s_bossDone;          /* a boss was defeated on this place on this visit (MPF_BOSSDONE) */
/* v4 */
static int       s_okDefeat;          /* both Boss_BeginDefeatSequence tail jumps wrapped (story / chain defeats routed) */
static int       s_okGrab;            /* grab ticks verified (grab forwarding, carry hold, dangling-carrier guard) */
static int       s_okThrow;           /* thrown food reaches mirrors */
static uint8_t   s_okVisFn[8];        /* per species post-tick (VISF_*) */
static int       s_okIcon;            /* v5: status-condition icons on mirrors */
static int       s_okItem;            /* v5: thrown items' own effect applied on the authority */
static int       s_okGive;            /* v7: hand-fed items too (give_use_hook at +0x166DCE) */
static int       s_okEffGrab;         /* v8: bind / drain projectile hits start their action on the victim's PC */
static int       s_okHold;            /* v8: a forwarded grab holds, slams and throws the victim (grab_hold) */
static int       s_okProcXp;          /* v8: status-skill XP for a remote player's hit (proc_mask_hook at +0xA2465) */
static int       s_okAct;             /* v8: op 42 actions reach mirrors (action_hook at +0xAC90D) */
static int       s_okForm;            /* v10: a mirror changes form with its authority's actor (mir_form_change) */
static int       s_bossStory;         /* v10, mirror: a boss of this place took the story defeat on this visit (MEF_STORY) */
enum { VISF_PHASE, VISF_BONES, VISF_TINT, VISF_FLY, VISF_MOTION, VISF_N };
#define VIS_EVERY      10             /* authority ticks between MK_VIS */
static int       s_testBossHp = -1;   /* RF4MP_TEST_BOSS_HP */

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
static uint8_t *resolve_owner(uint8_t *a, int *projectile)   /* as Combat_ResolveHit (DESIGN.md 2.1) */
{
    int i;
    *projectile = 0;
    /* a spell whose caster is already gone can leave a stale task pointer behind (crash at the
     * task's +0x58 read, 2026-10-20): such an attack has no owner */
    __try {
        for (i = 0; i < 4 && a && (AT(uint32_t, a, A_FLAGS) & 0x100); i++) {   /* 4: an effect's effect still resolves to a mirror */
            uint8_t *task = AT(uint8_t *, a, A_TASK), *parent = task ? AT(uint8_t *, task, T_PARENT) : NULL;
            *projectile = 1;
            a = parent ? AT(uint8_t *, parent, T_WORK) : NULL;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { a = NULL; }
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

/* ---------------------------------------------------------------- places (v3) */
static uint8_t *dung(void)        { return RF4V(uint8_t *, MON_RVA_g_currentBossState); }
static uint16_t dung_mode(void)   { return RF4V(uint16_t, MON_RVA_g_dungeonMode); }
static uint32_t fnv32(uint32_t h, uint32_t v)
{
    int i;
    for (i = 0; i < 4; i++) { h ^= (v >> (8 * i)) & 0xFF; h *= 16777619u; }
    return h;
}
/* the grid byte of the current maze cell (NULL outside the maze) */
static uint8_t *cur_cell(void)
{
    uint8_t *dw = dung();
    uint32_t c;
    if (!dw || !maze_room(room_id())) return NULL;
    c = AT(uint16_t, dw, DW_CELL_X) + 14u * AT(uint16_t, dw, DW_CELL_Y);
    return (AT(uint16_t, dw, DW_CELL_X) < 14 && c < DW_GRID_BYTES) ? dw + DW_GRID + c : NULL;
}
/* the place key: 0 outside the maze; maze: hash(run seed, area, floor, door layout) << 8 | cell.
 * The door bits (high nibbles) are only written by the generator, so the key is stable while the
 * cells' types change as they are populated. Unknown layout: a key no other PC can have. */
static uint32_t place_now(void)
{
    uint8_t *dw = dung(), *cell;
    uint32_t h = 2166136261u, key;
    int i;
    if (!maze_room(room_id())) return 0;
    if (!dw || !s_okMaze || !(cell = cur_cell())) return 0xFFFFFF00u | (uint8_t)me_player();
    h = fnv32(h, (uint32_t)AT(uint64_t, dw, DW_SEED));
    h = fnv32(h, dung_mode());
    h = fnv32(h, AT(uint16_t, dw, DW_FLOOR));
    for (i = 0; i < DW_GRID_BYTES; i += 4) h = fnv32(h, AT(uint32_t, dw, DW_GRID + i) & 0xF0F0F0F0u);
    key = (h & 0xFFFFFF00u) | (uint32_t)(cell - dw);
    if ((key >> 8) == 0 || (key >> 8) == 0xFFFFFFu) key ^= 0x5A5A5A00u;
    return key;
}

/* ---------------------------------------------------------------- messages */

/* effects, actions and damage numbers only show something; kills, hits, attacks, tames and items change
 * the game. One boss barrage (26 scripted-action sites, op 42 actions, numbers) can fill the queue in a
 * frame: the visual kinds stop at 3/4, and a full queue gives up its oldest visual entry first */
static int out_visual(uint8_t kind) { return kind == MK_EFFECT || kind == MK_ACTION || kind == MK_NUMBER; }
static void out_push(const void *msg, int len, int reliable)
{
    OutMsg *o;
    int visual = len >= (int)sizeof(MonMsgHdr) && out_visual(((const MonMsgHdr *)msg)->kind);
    if (len > (int)sizeof s_out[0].b) return;
    if (visual && s_outN >= OUT_Q * 3 / 4) return;
    if (s_outN == OUT_Q) {
        int i, k = -1;
        for (i = 0; i < s_outN && k < 0; i++)
            if (out_visual(((const MonMsgHdr *)s_out[(s_outHead + i) % OUT_Q].b)->kind)) k = i;
        if (k < 0) { s_outHead = (s_outHead + 1) % OUT_Q; s_outN--; }   /* only real messages queued: the oldest goes */
        else {
            for (i = k; i < s_outN - 1; i++) s_out[(s_outHead + i) % OUT_Q] = s_out[(s_outHead + i + 1) % OUT_Q];
            s_outN--;
        }
    }
    o = &s_out[(s_outHead + s_outN) % OUT_Q];
    memcpy(o->b, msg, len);
    o->len = len;
    o->reliable = reliable;
    s_outN++;
}

static void fill_hdr_room(MonMsgHdr *h, uint8_t kind, int to, int from, uint16_t room, uint32_t place)
{
    h->type = s_msgType;
    h->kind = kind;
    h->from = (uint8_t)from;
    h->to = (uint8_t)to;
    h->room = room;
    h->count = 0;
    h->version = MON_VER;
    h->place = place;
}
static void fill_hdr(MonMsgHdr *h, uint8_t kind, int to, int from) { fill_hdr_room(h, kind, to, from, room_id(), place_now()); }

static void handle(int from_player, const uint8_t *msg, int len, int echoSide);

/* queue (from inside the hit system) or send now; echo mode loops it back */
static void send_msg(const void *msg, int len, int reliable, int queue)
{
    if (s_echo) { handle(-1, (const uint8_t *)msg, len, 1); return; }
    if (queue) out_push(msg, len, reliable);
    else mp_monster_send(reliable, msg, len);
}

/* queue = 1 from inside the game's tick chain (a defeat hook, the hit system) */
static void send_event_ex(int id, uint8_t gen, uint16_t chr, int killer, int32_t x, int32_t y, uint8_t kind,
                          uint16_t flags, int queue)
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
    e->flags = flags;
    e->x = x;
    e->y = y;
    send_msg(buf, sizeof buf, 1, queue);
    mp_log("monsters: %s id %d gen %u (char %u, killer %d%s%s%s)", kind == ME_KILL ? "KILL" : "DESPAWN",
           id, gen, chr, killer == MON_NOBODY ? -1 : killer, (flags & MEF_STORY) ? ", story defeat" : "",
           (flags & MEF_CHAIN) ? ", chain defeat" : "", (flags & MEF_FORCED) ? ", test key" : "");
    /* stats.c: a kill by this PC's party on a monster simulated here (not a gate, not the test key) */
    if (kind == ME_KILL && killer == me_player() && !s_echo && !(flags & MEF_FORCED) && (id < 10 || id >= MON_BOSS_ID0))
        stats_on_defeat(id >= MON_BOSS_ID0);
}
static void send_event_raw(int id, uint8_t gen, uint16_t chr, int killer, int32_t x, int32_t y, uint8_t kind)
{
    send_event_ex(id, gen, chr, killer, x, y, kind, 0, 0);
}
static void send_event(int id, const Trk *t, uint8_t kind)
{
    send_event_ex(id, t->gen, t->chr, t->killer, t->x, t->y, kind, kind == ME_KILL ? t->evFlags : 0, 0);
}

/* v8: status-skill XP. Combat_ApplyDamageAndEffects (+0xA2040) rolls a damaging hit's status conditions
 * with Combat_GetStatusProcMask (called at +0xA2465) and, when the attacker (a projectile resolved to its
 * caster) is a player, credits Combat_ApplyAttackEntry(attacker, 0x5B + 2 * bit) for each one (skill XP
 * rows of rf3ParamSkillData). A remote player's hit runs there with its puppet as the attacker (flags 8),
 * so nobody got it. The call is wrapped: while apply_player_hit runs Combat_ResolveHit the rolled mask is
 * kept and goes back in MonResult.procs; the attacker's PC calls the same function on its own player. */
static int     s_procCap;            /* apply_player_hit is inside its Combat_ResolveHit call */
static uint8_t s_procMask;           /* conditions rolled meanwhile */
static uint8_t s_resultProcs;        /* MonResult.procs of the next send_result */
static int64_t __fastcall proc_mask_hook(void *victim, void *ai)
{
    int64_t r = ((ProcMaskFn)RF4(MON_RVA_Combat_GetStatusProcMask))(victim, ai);
    if (s_procCap) s_procMask |= (uint8_t)(r & 0x7F);
    return r;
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
    r->procs = s_resultProcs;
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
    /* replayed as a non-projectile on the other PC: undo the melee-only fire boost (DESIGN.md 3) */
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

/* put a volume into this frame's HitTask pool (never twice: DESIGN.md 2.1) */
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

static Mir *mir_live(int id);
static void tame_reaction_show(const MonTameResult *r);
static void tame_reaction_tick(void);
static void tame_reaction_reset(void);

/* ---------------------------------------------------------------- monster effects (projectiles)
 * A monster's ranged attack is its attack timeline's op 43 (AnimEvent_Op43_TriggerEffectKind +0xAC940)
 * calling Effect_ApplyByKindAndSpawn(task, kind, level) (+0xECEC0) at +0xACC14: the kind handler
 * spawns the projectile as a child task of the caster, along the caster's facing +0x9E (12 units
 * ahead, sometimes with an RNG spread). A mirror never binds the timeline, so the other players saw
 * the attack animation without the projectile. On the authority the call is forwarded for a tracked
 * monster (MK_EFFECT: kind, level, both facing words, the RNG state); the mirror replays it 6 ticks
 * later (its playback runs that far behind) on its own task with the authority's RNG for the call.
 * The projectile it spawns is visual only: mon_pair_cb rejects every volume whose owner chain leads
 * to a mirror, and the real damage arrives as MK_ATTACK. Kinds 46/47 (alerts that broadcast to every
 * hostile here) are not forwarded. */
#define MON_RVA_Effect_ApplyByKindAndSpawn 0xECEC0
#define MON_SITE_Op43_Effect               0xACC14
#define MON_RVA_g_mmixRandomState          0xE980A8
#define FX_DELAY  ((uint32_t)(s_ad.d + 0.5))   /* the mirrors' playback delay */
#define FX_Q      16
#define MON_FX_KINDS 452                       /* g_effectKindSpawnTable's entries (see on_effect) */
typedef void (__fastcall *EffectFn)(void *task, uint16_t kind, int16_t level);
static struct { MonEffect e; uint32_t at; uint8_t act; } s_fxq[FX_Q];   /* act: v8 MK_ACTION */
static int s_fxN, s_okFx;

/* v8: the other direct callers of Effect_ApplyByKindAndSpawn on a monster's own task (rcx = [actor] at each
 * site, checked in IDA): the boss scripted actions of g_npcScriptedActionTable (+0x4D9EC0), which run as the
 * boss's state tick and spawn their projectiles, barrages and trails themselves, and 241's spike-armour
 * flash in Actor_PostTickFaceTargetWithAngleEaseAndSpikeArmorFlash (+0x162920: kind 0x154 every 16 frames
 * while moving with control 0x80000). Each E8 is pointed at effect_hook's thunk, so they reach mirrors as
 * MK_EFFECT like op 43; other casters pass straight through. */
static const uint32_t k_fxSites[] = {
    0x8D9A0,                                   /* ScriptedAction09_MultiWarpAttackThenReturnCenter, kind 0x100 */
    0x8E5DB, 0x8E632,                          /* ScriptedAction04_SpellCastFromAvailablePool, 0x88 / 0x96 */
    0x8E943,                                   /* ScriptedAction05_BossTransformWithBoneShake14, 0x99 */
    0x8F0BE, 0x8F249,                          /* ScriptedAction06_BossMultiPhaseUltimateAttack, 0xA7 / from its table */
    0x90A68,                                   /* ScriptedAction33_TeleportToMapCenterCinematic, 0x131 */
    0x91B11,                                   /* ScriptedAction14_MoveToArenaCornerBarrageAndSpellAttack, 0x137 */
    0x92020,                                   /* ScriptedAction18_MoveToArenaSinglePositionBarrageAttack, 0x138 */
    0x92353, 0x92367, 0x9237B, 0x923A4, 0x923E7,   /* Monster_TickWarpDashToTarget, 0x19F / 0x1A0 / 0x1A5 / 0x1A7 / 0x135 */
    0x92D44, 0x92DB5, 0x92DE7,                 /* ScriptedAction21_RiseThenLateralDashWithVfxTrail, 0x15A / 0x15B */
    0x934BC,                                   /* ScriptedAction22_AerialDiveToArenaPositionWithFollowupTeleport, 0x156 */
    0x93C46, 0x93C7B, 0x93CAD,                 /* ScriptedAction23_AerialAttackTripleHit, 0x157..0x159 */
    0x93FD5,                                   /* ScriptedAction24_AerialDiveBombingAttackVariantB, 0x15C */
    0x94378,                                   /* ScriptedAction25_26_AerialDiveBombingAttack, 0x15D */
    0x9476D,                                   /* ScriptedAction27_RiseChargeDiveTeleport, 0x15E */
    0x94AF0,                                   /* ScriptedAction28_AerialAttackVariantNorth, 0x15F */
    0x162B35,                                  /* 241's spike-armour flash, 0x154 */
};

/* v8: AnimEvent_Op42_TriggerActionAtActorPos (+0xAC8C0) spawns action `arg` on the actor's task with the
 * actor's position as payload; a mirror binds no timeline, so it never showed. The action ids the shipped
 * monster timelines use (as_atk_m_* / mb_*: 59, 74, 95, 97..101, 112, 127, 128) were checked in IDA: these
 * are sprite tasks that only read their parent (position, busy state); 97..99 end at once unless the parent
 * is in an attack tick (never on a mirror) and write its control bits, so they are left out. */
static int act_replayable(uint16_t k)
{
    return k == 59 || k == 74 || k == 95 || k == 100 || k == 101 || k == 112 || k == 127 || k == 128;
}

static int trk_id_of(const uint8_t *a)      /* live (not yet reported) tracked actor */
{
    int i;
    if (!a) return -1;
    for (i = 0; i < MON_IDS; i++) if (s_trk[i].actor == a && !s_trk[i].killSent) return i;
    return -1;
}

static void send_msg(const void *msg, int len, int reliable, int queue);
static void fill_hdr(MonMsgHdr *h, uint8_t kind, int to, int from);
static int me_player(void);

/* authority: op 43's effect call (inside the tick chain: the message is queued) */
static void __fastcall effect_hook(void *task, uint16_t kind, int16_t level)
{
    __try {
        uint8_t *caster = task ? AT(uint8_t *, task, 0xB0) : NULL;
        int id;
        if (s_ok && s_okFx && s_role == ROLE_AUTH && caster && kind != 46 && kind != 47 && (id = trk_id_of(caster)) >= 0) {
            uint8_t buf[sizeof(MonMsgHdr) + sizeof(MonEffect)];
            MonEffect *e = (MonEffect *)(buf + sizeof(MonMsgHdr));
            fill_hdr((MonMsgHdr *)buf, MK_EFFECT, MON_NOBODY, me_player());
            e->id = (uint8_t)id; e->gen = s_trk[id].gen; e->kind = kind; e->level = level;
            e->face9c = AT(uint16_t, caster, 0x9C); e->face9e = AT(uint16_t, caster, 0x9E);
            e->rng = RF4V(uint64_t, MON_RVA_g_mmixRandomState);
            send_msg(buf, sizeof buf, 1, 1);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    ((EffectFn)RF4(MON_RVA_Effect_ApplyByKindAndSpawn))(task, kind, level);
}

/* v8, authority: op 42's action call (inside the tick chain: queued) */
static int64_t __fastcall action_hook(void *task, uint16_t kind, void *payload)
{
    __try {
        uint8_t *caster = task ? AT(uint8_t *, task, T_WORK) : NULL;
        int id;
        if (s_ok && s_okAct && s_role == ROLE_AUTH && caster && act_replayable(kind) && (id = trk_id_of(caster)) >= 0) {
            uint8_t buf[sizeof(MonMsgHdr) + sizeof(MonEffect)];
            MonEffect *e = (MonEffect *)(buf + sizeof(MonMsgHdr));
            fill_hdr((MonMsgHdr *)buf, MK_ACTION, MON_NOBODY, me_player());
            e->id = (uint8_t)id; e->gen = s_trk[id].gen; e->kind = kind; e->level = 0;
            e->face9c = AT(uint16_t, caster, 0x9C); e->face9e = AT(uint16_t, caster, 0x9E);
            e->rng = RF4V(uint64_t, MON_RVA_g_mmixRandomState);
            send_msg(buf, sizeof buf, 1, 1);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return ((TriggerFn)RF4(MON_RVA_Action_TriggerAttacker))(task, kind, payload);
}

/* mirror: queue it; fx_tick casts it on the mirror when its playback reaches the moment */
static void on_effect(const uint8_t *msg, int len, int act)
{
    if (len < (int)(sizeof(MonMsgHdr) + sizeof(MonEffect)) || s_fxN >= FX_Q) return;
    if (!act && !s_okFx) return;   /* op 43's call site did not verify here: the effect function is not trusted */
    /* Effect_ApplyByKindAndSpawn calls g_effectKindSpawnTable[kind] (+0x4CE330, 452 entries up to the next
     * table, g_crateLoot_DUNG_G +0x4CF150) without a bound; Action_TriggerAttacker's g_actionConstructorTable
     * (+0x4C74E0, 496 entries) neither: act_replayable admits only ids far below that */
    if (!act && ((const MonEffect *)(msg + sizeof(MonMsgHdr)))->kind >= MON_FX_KINDS) return;
    if (act && !act_replayable(((const MonEffect *)(msg + sizeof(MonMsgHdr)))->kind)) return;
    s_fxq[s_fxN].e = *(const MonEffect *)(msg + sizeof(MonMsgHdr));
    s_fxq[s_fxN].at = s_tick + FX_DELAY;
    s_fxq[s_fxN].act = (uint8_t)act;
    s_fxN++;
}

/* ---------------------------------------------------------------- damage numbers
 * The game shows what a hit did to a monster (damage, misses, crits, poison ticks, heals) with
 * DamageNumber_Spawn (+0xB57F0) on the PC that applies it, which for a shared monster is the authority:
 * a mirror's hits are forwarded there (MK_ATTACK) and the mirror rejects its own, so only the player who
 * entered the map first saw any number. pvp.c's hook on every call site of DamageNumber_Spawn hands each
 * number to number_cb; on the authority one over a tracked monster goes to the room (MK_NUMBER: value,
 * kind, the two style bytes, x/y from the monster), and each mirror spawns it over its copy when its
 * playback reaches the moment (the playback delay, as the projectiles). Mirrors spawn no numbers of
 * their own over monsters: their hits never land locally. */
#define NUM_Q 32
static struct { MonNumber n; uint32_t at; } s_numq[NUM_Q];
static int s_numN;
static int s_numFeed;   /* pvp.c's number hooks are in: every number comes from the authority */
static void __fastcall number_cb(void *actor, int value, int x, int y, char kind, char a6, uint8_t a7)
{
    uint8_t buf[sizeof(MonMsgHdr) + sizeof(MonNumber)];
    MonNumber *n = (MonNumber *)(buf + sizeof(MonMsgHdr));
    int id;
    if (!s_ok || s_role != ROLE_AUTH || !value || (id = trk_id_of((uint8_t *)actor)) < 0) return;
    /* the queue (s_out, 32) also carries kills, hits and effects: an area attack on a pack makes many
     * numbers in one frame, which must never push a kill out (out_push also stops them at 3/4) */
    if (!s_echo && s_outN >= OUT_Q * 3 / 4) return;
    fill_hdr((MonMsgHdr *)buf, MK_NUMBER, MON_NOBODY, me_player());
    memset(n, 0, sizeof *n);
    n->id = (uint8_t)id; n->gen = s_trk[id].gen;
    n->kind = (uint8_t)kind; n->a6 = (uint8_t)a6; n->a7 = a7;
    n->value = value;
    n->dx = x - AT(int32_t, actor, A_X);
    n->dy = y - AT(int32_t, actor, A_Y);
    send_msg(buf, sizeof buf, 1, 1);   /* inside the tick chain: queued */
}

static void on_number(const uint8_t *msg, int len)
{
    if (len < (int)(sizeof(MonMsgHdr) + sizeof(MonNumber)) || s_numN >= NUM_Q) return;
    s_numq[s_numN].n = *(const MonNumber *)(msg + sizeof(MonMsgHdr));
    s_numq[s_numN].at = s_tick + FX_DELAY;
    s_numN++;
}

static void num_tick(void)
{
    int i, j = 0;
    for (i = 0; i < s_numN; i++) {
        const MonNumber *n = &s_numq[i].n;
        Mir *m;
        uint8_t *a;
        if ((int32_t)(s_tick - s_numq[i].at) < 0) { s_numq[j++] = s_numq[i]; continue; }
        m = n->id < MON_IDS ? mir_live(n->id) : NULL;
        if (!m || m->gen != n->gen || !(a = m->actor) || actor_gone(a)) continue;
        __try {
            ((DmgNumFn)RF4(MON_RVA_DamageNumber_Spawn))(a, n->value, AT(int32_t, a, A_X) + n->dx, AT(int32_t, a, A_Y) + n->dy,
                                                        (char)n->kind, (char)n->a6, n->a7);
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    s_numN = j;
}

static void fx_tick(void)
{
    int i, j = 0;
    for (i = 0; i < s_fxN; i++) {
        const MonEffect *e = &s_fxq[i].e;
        Mir *m;
        uint8_t *a, *task;
        if ((int32_t)(s_tick - s_fxq[i].at) < 0) { s_fxq[j++] = s_fxq[i]; continue; }
        m = e->id < MON_IDS ? mir_live(e->id) : NULL;
        if (!m || m->gen != e->gen || !(a = m->actor) || actor_gone(a) || !(task = AT(uint8_t *, a, A_TASK))) continue;
        __try {
            uint64_t rng = RF4V(uint64_t, MON_RVA_g_mmixRandomState);
            AT(uint16_t, a, 0x9C) = e->face9c;
            AT(uint16_t, a, 0x9E) = e->face9e;
            RF4V(uint64_t, MON_RVA_g_mmixRandomState) = e->rng;
            if (s_fxq[i].act) {
                /* v8: op 42's payload: the actor's x, y (+0x58), height +0x60, byte +20 bit 0 */
                uint8_t payload[112];
                memset(payload, 0, sizeof payload);
                memcpy(payload, a + A_X, 8);
                memcpy(payload + 8, a + A_DEPTH, 4);
                payload[20] |= 1;
                ((TriggerFn)RF4(MON_RVA_Action_TriggerAttacker))(task, e->kind, payload);
            } else
                ((EffectFn)RF4(MON_RVA_Effect_ApplyByKindAndSpawn))(task, e->kind, e->level);
            RF4V(uint64_t, MON_RVA_g_mmixRandomState) = rng;
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    s_fxN = j;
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
    int lo = s < 10 ? 0 : MON_GATE_ID0, hi = s < 10 ? 10 : MON_BOSS_ID0, i;
    if (s >= 0 && s < MON_BOSS_ID0 && !s_trk[s].actor) return s;
    for (i = lo; i < hi; i++) if (!s_trk[i].actor) return i;
    return -1;
}
static int is_gate_id(int id) { return id >= MON_GATE_ID0 && id < MON_BOSS_ID0; }
static int is_boss_id(int id) { return id >= MON_BOSS_ID0 && id < MON_IDS; }

/* ---------------------------------------------------------------- bosses (v3) */

static Mir *mir_by_actor(const uint8_t *a);

static int boss_char(uint32_t c) { return c >= 200 && c <= 253; }

/* a live boss actor of this PC (not one of our mirrors): char 200..253 with the boss-class flag 0x800
 * (Actor_SpawnByCharId sets it for exactly these chars) */
static int boss_candidate(uint8_t *a)
{
    uint32_t f;
    if (!a || !AT(void *, a, A_TASK) || !AT(void *, a, A_STATS)) return 0;
    f = AT(uint32_t, a, A_FLAGS);
    if (!(f & 0x800) || (f & (0x200 | 1)) || !boss_char(AT(uint32_t, a, A_CHAR))) return 0;
    return !mir_by_actor(a) && !actor_gone(a);
}
/* this PC's bosses: kill list (maze bosses, ProcDungeon slot 0/1) and the event actor list (event
 * bosses; Boss_BeginDefeatSequence reads the same list: mng +32 + 40*i, count u32 at +1280) */
static int boss_scan(uint8_t **out, int max)
{
    uint8_t *gm = gate_mng(), *mng = RF4V(uint8_t *, MON_RVA_g_eventActorMng);
    int n = 0, i, j;
    uint32_t cnt;
    for (i = 0; gm && i < 10 && n < max; i++) {
        uint8_t *a = AT(uint8_t *, gm, GM_KILL + 8 * i);
        if (boss_candidate(a)) out[n++] = a;
    }
    cnt = mng ? AT(uint32_t, mng, 1280) : 0;
    if (cnt > 32) cnt = 32;   /* 32 records of 40 bytes end at the count (+1280) */
    for (i = 0; i < (int)cnt && n < max; i++) {
        uint8_t *a = AT(uint8_t *, mng, 32 + 40 * i);
        int dup = 0;
        for (j = 0; j < n; j++) dup |= out[j] == a;
        if (!dup && boss_candidate(a)) out[n++] = a;
    }
    return n;
}

/* the authority's bosses are in no game slot, so their lifetime comes from a destroy wrapper */
static void __fastcall boss_destroy(void *actor, void *arg)
{
    DestroyFn orig = (DestroyFn)RF4(MON_RVA_Actor_DestroyAndFreeResources);
    int i;
    for (i = 0; i < BOSS_WRAPS; i++)
        if (s_bwrap[i].actor == actor) { if (s_bwrap[i].orig) orig = s_bwrap[i].orig; s_bwrap[i].actor = NULL; break; }
    for (i = MON_BOSS_ID0; i < MON_IDS; i++) if (s_trk[i].actor == actor) s_trk[i].gone = 1;
    orig(actor, arg);
}
static int boss_wrap(uint8_t *a)
{
    uint8_t *task = AT(uint8_t *, a, A_TASK);
    int i;
    if (!task) return 0;
    if (AT(void *, task, T_DESTROY) == (void *)boss_destroy) return 1;
    for (i = 0; i < BOSS_WRAPS; i++) if (s_bwrap[i].actor == a) s_bwrap[i].actor = NULL;   /* stale (address reused) */
    for (i = 0; i < BOSS_WRAPS; i++) if (!s_bwrap[i].actor) break;
    if (i == BOSS_WRAPS) return 0;
    s_bwrap[i].actor = a;
    s_bwrap[i].orig = AT(DestroyFn, task, T_DESTROY);
    AT(void *, task, T_DESTROY) = (void *)boss_destroy;
    return 1;
}
/* the actor is alive and stays this PC's: put its own destroy back */
static void boss_unwrap(uint8_t *a)
{
    uint8_t *task = AT(uint8_t *, a, A_TASK);
    int i;
    for (i = 0; i < BOSS_WRAPS; i++) {
        if (s_bwrap[i].actor != a) continue;
        if (task && AT(void *, task, T_DESTROY) == (void *)boss_destroy)
            AT(void *, task, T_DESTROY) = s_bwrap[i].orig ? (void *)s_bwrap[i].orig : RF4(MON_RVA_Actor_DestroyAndFreeResources);
        s_bwrap[i].actor = NULL;
    }
}
static int boss_tracked_any(void)
{
    int i;
    for (i = MON_BOSS_ID0; i < MON_IDS; i++) if (s_trk[i].actor && !s_trk[i].gone && !s_trk[i].killSent) return 1;
    return 0;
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

/* ---------------------------------------------------------------- HP scaling with the player count (hpscale)
 * Session option OPT_HP_SCALE (options.c; factors OPTV_HP_MONSTER / OPTV_HP_BOSS, percent per player beyond
 * the first). The authority scales a monster once, when trk_update starts tracking it: unhurt (a fresh
 * spawn) and never tracked or mirrored on this PC during this visit (s_hps). Max HP (+8), the base HP
 * (+0x1A4, so Actor_RecomputeStats +0xB0180 keeps the scaled max: Item_UseOnActor +0xB465A runs it for a
 * thrown item) and current HP (+0) are raised together (hpscale.h). Mirrors get the scaled values through
 * the stream (MonState.hp / hp_max) and never scale themselves; an adopter re-bases the mirror it makes
 * real so its own recomputes agree (hp_rebase). A scaled monster that becomes a party companion (tamed)
 * gets its own HP back. */
#define HPS_SEEN 96
static struct { uint8_t *actor; int32_t delta; } s_hps[HPS_SEEN];   /* delta = HP added to +8 and +0x1A4 here */
static int s_hpsNext;
static int s_hpsVer = -1;

static int hps_find(const uint8_t *a)
{
    int i;
    if (!a) return -1;
    for (i = 0; i < HPS_SEEN; i++) if (s_hps[i].actor == a) return i;
    return -1;
}
/* remember an actor this PC tracks or mirrors on this visit (adding `delta` to what it already carries) */
static void hps_note(uint8_t *a, int32_t delta)
{
    int i = hps_find(a);
    if (!a) return;
    if (i < 0) {
        for (i = 0; i < HPS_SEEN && s_hps[i].actor; i++) {}
        if (i == HPS_SEEN) { i = s_hpsNext; s_hpsNext = (s_hpsNext + 1) % HPS_SEEN; }   /* full: the oldest goes */
        s_hps[i].actor = a;
        s_hps[i].delta = 0;
    }
    s_hps[i].delta += delta;
}
static void hps_forget(const uint8_t *a)
{
    int i = hps_find(a);
    if (i >= 0) { s_hps[i].actor = NULL; s_hps[i].delta = 0; }
}
static void hps_clear(void) { memset(s_hps, 0, sizeof s_hps); s_hpsNext = 0; }

/* players in the session: everyone in the world (mp_player_room; the echo test counts as two) */
static int hps_players(void)
{
    int i, n = 0;
    for (i = 0; i < MON_PLAYERS; i++) n += mp_player_room(i) >= 0;
    if (s_echo && n < 2) n = 2;
    return n;
}

static void hps_read(const uint8_t *st, HpsStats *s)
{
    s->hp = AT(int32_t, st, S_HP); s->max = AT(int32_t, st, S_HP_MAX); s->base = AT(int32_t, st, S_BASE_HP);
}
static void hps_write(uint8_t *st, const HpsStats *s)
{
    AT(int32_t, st, S_HP) = s->hp; AT(int32_t, st, S_HP_MAX) = s->max; AT(int32_t, st, S_BASE_HP) = s->base;
}

/* trk_update: the authority just started tracking id; `fresh` = hps_find was -1 before trk_begin */
static void hps_scale(int id, int fresh)
{
    Trk *t = &s_trk[id];
    uint8_t *st;
    HpsStats s;
    int on = options_get(OPT_HP_SCALE), pct, players;
    int32_t old, d;
    if (!fresh || !on || !t->actor || t->gone || !(st = AT(uint8_t *, t->actor, A_STATS))) return;
    pct = options_value(t->boss ? OPTV_HP_BOSS : OPTV_HP_MONSTER);
    players = hps_players();
    hps_read(st, &s);
    if (!hps_should_scale(on, players, pct, s.hp, s.max, 0)) return;
    old = s.max;
    d = hps_apply(&s, hps_mult_q12(pct, players));
    if (d <= 0) return;
    hps_write(st, &s);
    hps_note(t->actor, d);
    t->hp = s.hp;
    mp_log("monsters: id %d (char %u%s): HP %d -> %d (+%d%% x %d extra players)", id, t->chr, t->boss ? ", boss" : "",
           old, s.max, pct, players - 1);
}

/* a scaled monster became this player's companion (tamed): its own HP back, the share of HP kept */
static void hps_unscale(uint8_t *a, const char *why)
{
    int i = hps_find(a);
    uint8_t *st;
    HpsStats s;
    int32_t old;
    if (i < 0 || s_hps[i].delta <= 0 || !(st = AT(uint8_t *, a, A_STATS))) return;
    hps_read(st, &s);
    old = s.max;
    hps_unapply(&s, s_hps[i].delta);
    hps_write(st, &s);
    s_hps[i].delta = 0;
    mp_log("monsters: char %u %s: HP scaling undone, max HP %d -> %d", AT(uint32_t, a, A_CHAR), why, old, s.max);
}
static void hps_party_tick(void)
{
    int i, j;
    for (j = 1; j < 3; j++) {
        uint8_t *p = party(j);
        if (!p) continue;
        for (i = 0; i < HPS_SEEN; i++) if (s_hps[i].actor == p && s_hps[i].delta > 0) hps_unscale(p, "joined the party");
    }
}
static void hps_options_tick(void)
{
    int v = options_version();
    if (v == s_hpsVer) return;
    if (s_hpsVer != -1 || options_get(OPT_HP_SCALE))
        mp_log("monsters: HP scaling %s (monsters +%d%%, bosses +%d%% per extra player; applies to monsters that appear from now on)",
               options_get(OPT_HP_SCALE) ? "on" : "off", options_value(OPTV_HP_MONSTER), options_value(OPTV_HP_BOSS));
    s_hpsVer = v;
}
/* a mirror made real (adoption, unbinding, a tame): the base that makes its own Actor_RecomputeStats give the
 * max HP the stream wrote (an authority's scaled max), so a later recompute does not shrink it */
static void hp_rebase(Mir *m)
{
    uint8_t *st = m->actor ? AT(uint8_t *, m->actor, A_STATS) : NULL;
    int32_t nb, d;
    if (!st || !m->natSaved || AT(int32_t, st, S_HP_MAX) <= 0) return;
    nb = hps_rebase(AT(int32_t, st, S_HP_MAX), m->natExtra);
    d = nb - AT(int32_t, st, S_BASE_HP);
    if (!d) return;
    AT(int32_t, st, S_BASE_HP) = nb;
    hps_note(m->actor, d);
}

/* ---------------------------------------------------------------- level scaling with the player count (lvlscale)
 * Session option OPT_LVL_SCALE (options.c; factors OPTV_LVL_MONSTER / OPTV_LVL_BOSS, percent of the level per
 * player beyond the first, lvlscale.h). The sibling of hpscale: the authority raises a monster once, when
 * trk_update starts tracking it, under hps_scale's rules (fresh on this visit, unhurt), with the game's own
 * Actor_AdvanceLevelByDays (+0xB32D0: base HP, str / int / vit, atk / def / mat / mdf, kill XP +444 per
 * level, then Actor_RecomputeStats +0xB0180), BEFORE hps_scale, so the HP factor applies to the raised max.
 * The resist bumps that function adds once per call (+0x30 +8, +0x4C +4: +0xB3A27..+0xB3A69) are put back,
 * so only the level-driven stats change. Mirrors spawn at the streamed (raised) level as before; the levels
 * added travel in MonState.lvl_added, so a mirror splits its own raise (natural first, then the added part,
 * recorded the same way) and a bound own boss or scene copy gets the same raise. Not raised: gates (their
 * wave members copy the gate's level when it is 16+ above theirs, +0x1E8EF8..+0x1E8F10, so a raised gate
 * would raise its members twice) and a summon or minion whose level matches a raised caster's
 * (lvs_summon_like: it copied the raise). A raised monster that becomes a companion (tamed) gets its
 * natural stats back; the tame roll sees the natural level (lvs_tame_push). */
#define LVS_SEEN 96
typedef struct {
    uint8_t  *actor;
    uint16_t  chr;     /* actor +0x08 when raised (a form change rebuilds the stats: no undo then) */
    uint16_t  raised;  /* stats +440 right after the raise */
    LvsDelta  d;       /* what the raise added (d.level 0 = nothing) */
} LvsRec;
static LvsRec s_lvs[LVS_SEEN];
static int s_lvsNext;
static int s_lvsVer = -1;
static int s_lvsOk = -1;   /* Actor_RecomputeStats has the expected bytes (checked once) */

#define MON_RVA_Actor_RecomputeStats              0xB0180   /* (actor): totals from the base stats, +0 kept */
#define S_RES_WILL     0x30       /* lvlscale: will resist Q12 (+8 per Actor_AdvanceLevelByDays call, +0xB3A27) */
#define S_RES_CRIT     0x4C       /* lvlscale: crit resist Q12 (+4 per call, +0xB3A4E) */
#define S_BASE_STR     0x1AC      /* lvlscale: BaseStatRec_t +0x0C / +0x10 / +0x14, low 24 bits */
#define S_BASE_INT     0x1B0
#define S_BASE_VIT     0x1B4
#define S_BASE_ATK     0x1C4      /* lvlscale: BaseStatRec_t +0x24 / +0x26 / +0x28 / +0x2A, u16 */
#define S_BASE_DEF     0x1C6
#define S_BASE_MAT     0x1C8
#define S_BASE_MDF     0x1CA

static int lvs_ok(void)
{
    static const uint8_t sig[10] = {0x48,0x8B,0xC4,0x53,0x55,0x41,0x56,0x41,0x57,0x48};
    if (s_lvsOk < 0) {
        s_lvsOk = !memcmp(RF4(MON_RVA_Actor_RecomputeStats), sig, sizeof sig);
        if (!s_lvsOk) mp_log("monsters: Actor_RecomputeStats at +%X has unexpected bytes; level scaling off", MON_RVA_Actor_RecomputeStats);
    }
    return s_lvsOk;
}

static LvsRec *lvs_find(const uint8_t *a)
{
    int i;
    if (!a) return NULL;
    for (i = 0; i < LVS_SEEN; i++) if (s_lvs[i].actor == a) return &s_lvs[i];
    return NULL;
}
static LvsRec *lvs_slot(uint8_t *a)
{
    LvsRec *r = lvs_find(a);
    int i;
    if (r) return r;
    for (i = 0; i < LVS_SEEN && s_lvs[i].actor; i++) {}
    if (i == LVS_SEEN) { i = s_lvsNext; s_lvsNext = (s_lvsNext + 1) % LVS_SEEN; }   /* full: the oldest goes */
    memset(&s_lvs[i], 0, sizeof s_lvs[i]);
    s_lvs[i].actor = a;
    return &s_lvs[i];
}
static void lvs_forget(const uint8_t *a)
{
    LvsRec *r = lvs_find(a);
    if (r) memset(r, 0, sizeof *r);
}
static void lvs_clear(void) { memset(s_lvs, 0, sizeof s_lvs); s_lvsNext = 0; }

static void lvs_read(const uint8_t *st, LvsBase *b)
{
    b->hp = AT(int32_t, st, S_BASE_HP);
    b->str = AT(uint32_t, st, S_BASE_STR); b->intl = AT(uint32_t, st, S_BASE_INT); b->vit = AT(uint32_t, st, S_BASE_VIT);
    b->level = AT(uint16_t, st, S_LEVEL);
    b->xp = AT(uint32_t, st, S_KILL_XP);
    b->atk = AT(uint16_t, st, S_BASE_ATK); b->def = AT(uint16_t, st, S_BASE_DEF);
    b->mat = AT(uint16_t, st, S_BASE_MAT); b->mdf = AT(uint16_t, st, S_BASE_MDF);
}
static void lvs_write(uint8_t *st, const LvsBase *b)
{
    AT(int32_t, st, S_BASE_HP) = b->hp;
    AT(uint32_t, st, S_BASE_STR) = b->str; AT(uint32_t, st, S_BASE_INT) = b->intl; AT(uint32_t, st, S_BASE_VIT) = b->vit;
    AT(uint16_t, st, S_LEVEL) = b->level;
    AT(uint32_t, st, S_KILL_XP) = b->xp;
    AT(uint16_t, st, S_BASE_ATK) = b->atk; AT(uint16_t, st, S_BASE_DEF) = b->def;
    AT(uint16_t, st, S_BASE_MAT) = b->mat; AT(uint16_t, st, S_BASE_MDF) = b->mdf;
}

/* raise actor a by k levels with the game's function and record what it added; returns the levels added */
static int lvs_raise(uint8_t *a, int k)
{
    uint8_t *st = AT(uint8_t *, a, A_STATS);
    LvsBase b0, b1;
    LvsRec *r;
    int32_t will, crit;
    if (k <= 0 || !st || !lvs_ok()) return 0;
    lvs_read(st, &b0);
    will = AT(int32_t, st, S_RES_WILL);
    crit = AT(int32_t, st, S_RES_CRIT);
    ((LevelFn)RF4(MON_RVA_Actor_AdvanceLevelByDays))(a, (uint32_t)k);
    if (!(st = AT(uint8_t *, a, A_STATS))) return 0;
    AT(int32_t, st, S_RES_WILL) = will;   /* its once-per-call bumps: not level-driven */
    AT(int32_t, st, S_RES_CRIT) = crit;
    lvs_read(st, &b1);
    r = lvs_slot(a);
    r->chr = (uint16_t)AT(uint32_t, a, A_CHAR);
    r->raised = b1.level;
    r->d = lvs_diff(&b0, &b1);
    return r->d.level;
}

/* the levels this PC added to actor a that are still in place (MonState.lvl_added) */
static uint8_t lvs_sent(const uint8_t *a)
{
    const LvsRec *r = lvs_find(a);
    const uint8_t *st = a ? AT(uint8_t *, a, A_STATS) : NULL;
    if (!r || r->d.level <= 0 || !st || AT(uint16_t, st, S_LEVEL) != r->raised) return 0;
    return (uint8_t)(r->d.level > LVS_ADD_MAX ? LVS_ADD_MAX : r->d.level);
}

/* trk_update: the authority just started tracking id; `fresh` as for hps_scale (call it first) */
static void lvs_scale(int id, int fresh)
{
    Trk *t = &s_trk[id];
    uint8_t *st, *gm = gate_mng();
    int on = options_get(OPT_LVL_SCALE), pct, players, lv, k, i;
    if (!fresh || !on || !t->actor || t->gone || is_gate_id(id) || !(st = AT(uint8_t *, t->actor, A_STATS))) return;
    pct = options_value(t->boss ? OPTV_LVL_BOSS : OPTV_LVL_MONSTER);
    players = hps_players();
    if (!lvs_should_scale(on, players, pct, AT(int32_t, st, S_HP), AT(int32_t, st, S_HP_MAX), 0)) return;
    lv = AT(uint16_t, st, S_LEVEL);
    if (!t->boss && gm && !gate_member(gm, t->actor) && !monspawn_track(t->actor))
        for (i = 0; i < LVS_SEEN; i++) {   /* a summon or minion of a raised caster carries its raise already */
            const LvsRec *r = &s_lvs[i];
            if (r->actor && r->actor != t->actor && r->d.level > 0 && trk_id_of(r->actor) >= 0 && lvs_summon_like(lv, r->raised)) {
                mp_log("monsters: id %d (char %u, level %d): not raised (copied the raised level %u of a caster)", id, t->chr, lv, r->raised);
                return;
            }
        }
    k = lvs_add_levels(lv, pct, players);
    if ((k = lvs_raise(t->actor, k)) <= 0) return;
    /* it was unhurt (lvs_should_scale): it stays so (Actor_DecrementHP(-gain) at the end of the raise caps
     * +0 at +8; this also holds if a bonus grew +8 by more than the base gain), so hps_scale takes it next */
    AT(int32_t, st, S_HP) = AT(int32_t, st, S_HP_MAX);
    t->hp = hp_of(t->actor);
    mp_log("monsters: id %d (char %u%s): level %d -> %d (+%d%% x %d extra players; max HP %d)", id, t->chr, t->boss ? ", boss" : "",
           lv, lv + k, pct, players - 1, AT(int32_t, st, S_HP_MAX));
}

/* mirror spawn (mir_spawn): from the char's own level up to the streamed one, the authority's added levels
 * (s->lvl_added) as a separate, recorded raise; nothing added = the one call as before */
static void lvs_mirror_level(uint8_t *a, const MonState *s)
{
    uint8_t *st = AT(uint8_t *, a, A_STATS);
    int lv, add = s->lvl_added, nat;
    if (!st || s->level <= (lv = AT(uint16_t, st, S_LEVEL))) return;
    nat = s->level - add;
    if (add <= 0 || nat < lv || !lvs_ok()) {
        ((LevelFn)RF4(MON_RVA_Actor_AdvanceLevelByDays))(a, (uint32_t)(s->level - lv));
        return;
    }
    if (nat > lv) ((LevelFn)RF4(MON_RVA_Actor_AdvanceLevelByDays))(a, (uint32_t)(nat - lv));
    lvs_raise(a, add);
}
/* a bound own boss or scene copy (boss_bind, event_bind): its own level, plus what the authority added */
static void lvs_bound_raise(uint8_t *a, const MonState *s)
{
    uint8_t *st = AT(uint8_t *, a, A_STATS);
    int lv, k;
    if (!st || s->lvl_added == 0 || lvs_find(a)) return;
    lv = AT(uint16_t, st, S_LEVEL);
    k = s->level > lv ? s->level - lv : 0;
    if (k > s->lvl_added) k = s->lvl_added;
    if ((k = lvs_raise(a, k)) > 0)
        mp_log("monsters: bound copy of id %d (char %u): level %d -> %d (the authority's level scaling)", s->id, s->char_id, lv, lv + k);
}

/* a raised monster became this player's companion (tamed): its natural stats back, the share of HP kept */
static void lvs_unscale(uint8_t *a, const char *why)
{
    LvsRec *r = lvs_find(a);
    uint8_t *st;
    LvsBase b;
    int32_t hp, max0, max1;
    if (!r || r->d.level <= 0 || !(st = AT(uint8_t *, a, A_STATS)) || !lvs_ok()) return;
    if (AT(uint16_t, st, S_LEVEL) != r->raised || (uint16_t)AT(uint32_t, a, A_CHAR) != r->chr) {
        mp_log("monsters: char %u %s: level scaling not undone (level or form changed since)", AT(uint32_t, a, A_CHAR), why);
        memset(&r->d, 0, sizeof r->d);
        return;
    }
    hp = AT(int32_t, st, S_HP);
    max0 = AT(int32_t, st, S_HP_MAX);
    lvs_read(st, &b);
    lvs_undo(&b, &r->d);
    lvs_write(st, &b);
    ((ActorFn)RF4(MON_RVA_Actor_RecomputeStats))(a);   /* the totals from the natural bases (+0 kept) */
    max1 = AT(int32_t, st, S_HP_MAX);
    AT(int32_t, st, S_HP) = hps_prop(hp, max0, max1);
    mp_log("monsters: char %u %s: level scaling undone, level %u -> %u, max HP %d -> %d", AT(uint32_t, a, A_CHAR), why,
           r->raised, b.level, max0, max1);
    memset(&r->d, 0, sizeof r->d);
}
static void lvs_party_tick(void)
{
    int j;
    for (j = 1; j < 3; j++) {
        uint8_t *p = party(j);
        const LvsRec *r = lvs_find(p);
        if (r && r->d.level > 0) lvs_unscale(p, "joined the party");
    }
}
static void lvs_options_tick(void)
{
    int v = options_version();
    if (v == s_lvsVer) return;
    if (s_lvsVer != -1 || options_get(OPT_LVL_SCALE))
        mp_log("monsters: level scaling %s (monsters +%d%%, bosses +%d%% of the level per extra player; applies to monsters that appear from now on)",
               options_get(OPT_LVL_SCALE) ? "on" : "off", options_value(OPTV_LVL_MONSTER), options_value(OPTV_LVL_BOSS));
    s_lvsVer = v;
}
/* the tame roll (tame_roll_hook, tame_roll_on) sees the natural level of a raised monster, so taming
 * is not made harder (chance >> (gap / 2) above the player's level, +0x97187); returns the level to
 * put back, 0 = nothing changed */
static uint16_t lvs_tame_push(uint8_t *mon)
{
    const LvsRec *r = lvs_find(mon);
    uint8_t *st = mon ? AT(uint8_t *, mon, A_STATS) : NULL;
    uint16_t cur;
    if (!r || !st || r->d.level <= 0 || (uint16_t)AT(uint32_t, mon, A_CHAR) != r->chr) return 0;
    cur = AT(uint16_t, st, S_LEVEL);
    AT(uint16_t, st, S_LEVEL) = (uint16_t)lvs_tame_level(cur, r->raised, r->d.level);
    return AT(uint16_t, st, S_LEVEL) != cur ? cur : 0;
}
static void lvs_tame_pop(uint8_t *mon, uint16_t lv)
{
    uint8_t *st = mon ? AT(uint8_t *, mon, A_STATS) : NULL;
    if (lv && st) AT(uint16_t, st, S_LEVEL) = lv;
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
    hps_note(a, 0);   /* hpscale: tracked on this visit, never scaled again */
    if (is_boss_id(id)) {
        t->boss = 1;
        t->slot = -1;
        if (!boss_wrap(a)) { t->gone = 1; t->killSent = 1; mp_log("monsters: boss char %u not tracked (no wrapper slot)", t->chr); }
    }
}

/* this tick's view of one tracked id */
static void trk_tick(int id)
{
    Trk *t = &s_trk[id];
    if (!t->actor || t->killSent) return;
    if (t->gone || actor_gone(t->actor)) {              /* defeat cleanup ran (or the game removed it) */
        /* v4: a monster force-defeated this frame (boss chain, HP set to 0 and cleaned up at once) had
         * HP > 0 in the cache; it is still allocated while in its slot, so read it once more */
        if (!t->gone && !t->boss && slot_actor(gate_mng(), t->slot) == t->actor) t->hp = hp_of(t->actor);
        send_event(id, t, t->hp <= 0 ? ME_KILL : ME_DESPAWN);
        t->killSent = 1;
        hps_forget(t->actor);   /* dying or freed (the address may be reused by a new monster) */
        lvs_forget(t->actor);   /* lvlscale: the same */
        return;
    }
    {   /* stats.c: HP this PC's party took off it since the last tick (a remote player's hit points +288 at its puppet) */
        int32_t hp1 = hp_of(t->actor);
        if (hp1 < t->hp && t->hp > 0 && !s_echo && killer_of(t->actor) == me_player()) stats_on_damage_dealt(t->hp - (hp1 > 0 ? hp1 : 0));
        t->hp = hp1;
    }
    {   /* v10: the form the authority shows (bossform.h): actor +0x08 once no form-change cinematic holds
         * stats +172 bit 0x100 (ScriptedAction11 +0x8F3F0 swaps the model at its end), so states, KILL and
         * the mirrors' model change follow the model the players see */
        uint8_t *st = AT(uint8_t *, t->actor, A_STATS);
        uint16_t shown = bf_shown(t->chr, (uint16_t)AT(uint32_t, t->actor, A_CHAR), st ? AT(uint32_t, st, S_STATUS) : 0);
        if (shown != t->chr) {
            mp_log("monsters: id %d changed form here: char %u -> %u (streamed to the mirrors)", id, t->chr, shown);
            t->chr = shown;
        }
    }
    if (t->boss && t->hp <= 0) {
        /* a boss's defeat sequence (explosion, event) runs for seconds: every PC starts its own now */
        int k = killer_of(t->actor);
        if (k != MON_NOBODY) t->killer = (uint8_t)k;
        send_event(id, t, ME_KILL);
        t->killSent = 1;
        s_bossDone = 1;
        return;
    }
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

/* v4: both tail jumps to Boss_BeginDefeatSequence (Actor_OnHitDispatchKnockbackOrDefeat's HP <= 0 path,
 * Actor_TickKnockdownRecover) come here. On the authority a tracked boss's defeat is reported at once,
 * whatever the defeat does: the explosion, the story path (239 / 236 in room 347: healed, a story event
 * queued, the boss stays; HP may never be seen at 0) or a force-defeat chain (240 / 248: every other
 * kill-list entry gets HP 0 and Actor_OnDefeatedCleanup inside the call; those are marked so their
 * removal is reported as KILL). Returns what the original returns. */
static int boss_drop_rule_matches(const BossDropRule *r, const void *actor)
{
    return r->actor == actor && r->task == AT(void *, actor, A_TASK) && r->chr == AT(uint32_t, actor, A_CHAR);
}

static void boss_drop_rule_set(const void *actor, int source)
{
    int i, freeSlot = -1;
    if (!actor) return;
    for (i = 0; i < (int)(sizeof s_bossDropRules / sizeof s_bossDropRules[0]); i++) {
        if (s_bossDropRules[i].actor == actor) {
            if (boss_drop_rule_matches(&s_bossDropRules[i], actor)) { s_bossDropRules[i].mode = source ? 1 : 2; return; }
            memset(&s_bossDropRules[i], 0, sizeof s_bossDropRules[i]);
        }
        if (!s_bossDropRules[i].actor && freeSlot < 0) freeSlot = i;
    }
    if (freeSlot >= 0) {
        s_bossDropRules[freeSlot].actor = actor;
        s_bossDropRules[freeSlot].task = AT(void *, actor, A_TASK);
        s_bossDropRules[freeSlot].chr = AT(uint32_t, actor, A_CHAR);
        s_bossDropRules[freeSlot].mode = source ? 1 : 2;
    }
    else if (!s_bossDropOverflowLogged) {
        s_bossDropOverflowLogged = 1;
        mp_log("monsters: boss drop rule table full; leaving further drops local rather than suppressing them");
    }
}

int monsters_boss_drop_mode(const void *actor)
{
    int i;
    if (!actor) return 0;
    for (i = 0; i < (int)(sizeof s_bossDropRules / sizeof s_bossDropRules[0]); i++)
        if (s_bossDropRules[i].actor == actor) {
            if (boss_drop_rule_matches(&s_bossDropRules[i], actor)) return s_bossDropRules[i].mode;
            memset(&s_bossDropRules[i], 0, sizeof s_bossDropRules[i]);
        }
    return 0;
}

void monsters_boss_drop_done(const void *actor)
{
    int i;
    for (i = 0; actor && i < (int)(sizeof s_bossDropRules / sizeof s_bossDropRules[0]); i++)
        if (s_bossDropRules[i].actor == actor) { memset(&s_bossDropRules[i], 0, sizeof s_bossDropRules[i]); return; }
}

static int64_t __fastcall defeat_hook(uint8_t *a)
{
    uint8_t *gm = gate_mng(), *before[10];
    int id = -1, i, k;
    int64_t r;
    if (s_ok && s_okBoss && s_role == ROLE_AUTH && a) id = trk_id_of(a);
    else if (s_role != ROLE_AUTH && a && monsters_boss_drop_mode(a)) {
        /* A bound event boss can become this guest's real actor after a story defeat. Its marker
         * carries that ownership across promotion; refresh the source using this final defeat. */
        k = killer_of(a);
        boss_drop_rule_set(a, s_killerOnly && k != MON_NOBODY && k == me_player());
    }
    if (id >= MON_BOSS_ID0 && id < MON_IDS) {
        Trk *t = &s_trk[id];
        k = killer_of(a);
        t->killer = (uint8_t)k; /* no final attacker means no credited killer; don't reuse an old one */
        /* Choose from this defeat's attacker; with no credited killer, the authority supplies the set. */
        boss_drop_rule_set(a, !s_killerOnly || k == MON_NOBODY || k == me_player());
    }
    memset(before, 0, sizeof before);
    for (i = 0; id >= 0 && gm && i < 10; i++) before[i] = AT(uint8_t *, gm, GM_KILL + 8 * i);
    r = ((DefeatFn)RF4(MON_RVA_Boss_BeginDefeatSequence))(a);
    if (id < 0) return r;
    if (is_boss_id(id) && tick_of(a) != RF4(MON_RVA_Monster_TickBossDefeatExplosion))
        monsters_boss_drop_done(a); /* the story path keeps the actor alive; a later defeat picks again */
    /* chain: entries that the call force-defeated (still allocated: destroyed later this frame) */
    for (i = 0; i < 10; i++) {
        if (!before[i] || before[i] == a || (k = trk_id_of(before[i])) < 0 || s_trk[k].boss) continue;
        if (hp_of(before[i]) <= 0 && actor_gone(before[i])) { s_trk[k].hp = 0; s_trk[k].evFlags |= MEF_CHAIN; }
    }
    if (is_boss_id(id) && !s_trk[id].killSent) {
        Trk *t = &s_trk[id];
        int kk = killer_of(a);
        t->killer = (uint8_t)kk;
        t->x = AT(int32_t, a, A_X);
        t->y = AT(int32_t, a, A_Y);
        t->hp = 0;
        if (tick_of(a) != RF4(MON_RVA_Monster_TickBossDefeatExplosion)) t->evFlags |= MEF_STORY;
        send_event_ex(id, t->gen, t->chr, t->killer, t->x, t->y, ME_KILL, t->evFlags, 1);
        t->killSent = 1;
        s_bossDone = 1;
    }
    return r;
}

/* kill-list monsters that no gate spawned are shared too on a maze floor (ProcDungeon's waves and
 * mimics) and while a boss is shared (its effect summons, Monster_SpawnLeveledAndTrackInKillList) */
static int share_all_kill_list(void)
{
    return maze_room(room_id()) || (s_okBoss && boss_tracked_any());
}

static void trk_update(void)
{
    uint8_t *gm = gate_mng(), *bosses[8];
    int i, s, n, all;
    if (!gm) return;
    /* an actor that left its slot was reaped (bosses: no slot, the destroy wrapper says) */
    for (i = 0; i < MON_BOSS_ID0; i++)
        if (s_trk[i].actor && slot_actor(gm, s_trk[i].slot) != s_trk[i].actor) trk_drop(i, 1);
    for (i = MON_BOSS_ID0; i < MON_IDS; i++)
        if (s_trk[i].actor && s_trk[i].gone && s_trk[i].killSent) { s_trk[i].actor = NULL; s_trk[i].killSent = 0; }
    /* bosses first (they decide whether every kill-list monster is shared) */
    if (s_okBoss) {
        n = boss_scan(bosses, 8);
        for (i = 0; i < n; i++) {
            int id;
            int fresh;
            uint16_t chr;
            if (trk_any_of(bosses[i]) >= 0 || hp_of(bosses[i]) <= 0) continue;
            chr = (uint16_t)AT(uint32_t, bosses[i], A_CHAR);
            /* A late joiner can adopt the streamed boss while its deferred room-entry scene is
             * resuming. Some scene paths still create a local copy despite the spawn-op guard. Keep
             * the adopted actor as the sole boss and destroy any same-character copy before tracking
             * it as another authority boss. */
            for (id = MON_BOSS_ID0; id < MON_IDS; id++) {
                Trk *kept = &s_trk[id];
                if (kept->actor && kept->adopted && !kept->gone && !kept->killSent
                    && kept->chr == chr && hp_of(kept->actor) > 0) break;
            }
            if (id < MON_IDS || monsters_has_boss_char(chr)) {
                int keptId = id < MON_IDS ? id : -1;
                AT(uint32_t, bosses[i], A_FLAGS) |= 0x10000000u; /* hide it before its destroy countdown */
                ((ActorFn)RF4(MON_RVA_Task_MarkForDestruction))(bosses[i]);
                mp_log("monsters: discarded duplicate boss char %u; existing shared boss remains (id %d)", chr, keptId);
                continue;
            }
            for (id = MON_BOSS_ID0; id < MON_IDS && s_trk[id].actor; id++) {}
            if (id == MON_IDS) break;
            fresh = hps_find(bosses[i]) < 0;
            trk_begin(id, bosses[i], -1, 0);
            if (!s_trk[id].gone) mp_log("monsters: boss char %u tracked as id %d", s_trk[id].chr, id);
            lvs_scale(id, fresh);   /* lvlscale: the level first, then the HP factor on the new max */
            hps_scale(id, fresh);
        }
    }
    /* new actors: gates, and kill-list monsters that a live gate spawned (all of them, see above) */
    all = share_all_kill_list();
    for (s = 0; s < 12; s++) {
        uint8_t *a = slot_actor(gm, s);
        int id;
        if (!a || trk_any_of(a) >= 0 || mir_by_actor(a)) continue;
        /* monspawn.c: a scene-spawned (event) monster it put into the kill list is shared too */
        if (actor_gone(a) || !share_filter(a) || (s < 10 && !all && !gate_member(gm, a) && !monspawn_track(a))) continue;
        if ((id = trk_alloc(s)) >= 0) {
            int fresh = hps_find(a) < 0;
            trk_begin(id, a, s, 0);
            lvs_scale(id, fresh);   /* lvlscale: the level first, then the HP factor on the new max */
            hps_scale(id, fresh);
        }
    }
    for (i = 0; i < MON_IDS; i++) trk_tick(i);
}

/* is the tracked actor of id provably alive: still in its game slot (then the game keeps it
 * allocated), or a boss whose destroy has not run */
static int trk_in_slot(int id)
{
    const Trk *t = &s_trk[id];
    if (!t->actor || room_id() != s_room) return 0;
    if (t->boss) return !t->gone;
    return slot_actor(gate_mng(), t->slot) == t->actor;
}

/* forget every tracked actor. Actors are only touched when they are provably still alive (still in
 * their gate_mng slot on the same room): killActors = destroy them silently, and undo our control 0x40. */
static void trk_clear_all(int killActors)
{
    int i;
    for (i = 0; i < MON_IDS; i++) {
        Trk *t = &s_trk[i];
        if (t->actor && trk_in_slot(i)) {
            if (!t->killSent && t->forcedNear && !t->hadNearBit) AT(uint32_t, t->actor, A_CONTROL) &= ~0x40u;
            if (!t->killSent && killActors && !actor_gone(t->actor)) ((ActorFn)RF4(MON_RVA_Task_MarkForDestruction))(t->actor);
            else if (t->boss) boss_unwrap(t->actor);     /* stays this PC's: its own destroy back */
        }
        t->actor = NULL;
        t->killSent = 0;
        t->gone = 0;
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
        if (!t->actor || t->killSent || t->gone) continue;
        for (k = 1; k <= RB_N && !isNear; k++) {   /* v7: companion puppets too */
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
        if (!a || t->killSent || t->gone) continue;
        stats = AT(uint8_t *, a, A_STATS);
        node = AT(uint8_t *, a, A_NODE);
        model = AT(uint8_t *, a, A_MODEL);
        o = &st[n++];
        memset(o, 0, sizeof *o);
        o->id = (uint8_t)i;
        o->gen = t->gen;
        o->char_id = t->chr;
        o->level = stats ? AT(uint16_t, stats, S_LEVEL) : 1;
        o->lvl_added = lvs_sent(a);   /* lvlscale: the levels this PC's level scaling added (0 = none) */
        if (is_boss_id(i)) o->flags |= MSF_BOSS;
        else if (i >= MON_GATE_ID0) o->flags |= MSF_GATE;
        else if (gm) { int g = gate_id_of_member(gm, a); o->gate = (uint8_t)(g >= 0 ? g - MON_GATE_ID0 + 1 : 0); }
        if (i < MON_GATE_ID0 && monspawn_track(a)) o->flags |= MSF_EVENT;   /* monspawn.c: a scene's monster */
        if (node && (AT(uint32_t, node, N_FLAGS) & 1)) o->flags |= MSF_HIDDEN;
        if (stats && AT(int32_t, stats, S_HP) <= 0) o->flags |= MSF_DYING;
        /* control 0x20 or status 0x20 (invulnerable: intro phases, defeat): Combat_ResolveHit would
         * reject the hit, so the mirror does not pretend to take it */
        if ((AT(uint32_t, a, A_CONTROL) & 0x20) || (stats && (AT(uint32_t, stats, S_STATUS) & 0x20))) o->flags |= MSF_UNTOUCHABLE;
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
            o->status = (uint16_t)AT(uint32_t, stats, S_STATUS);
        }
        o->ailments = (uint8_t)(AT(uint32_t, a, A_AILMENTS) & 0x7F);
    }
    h->count = (uint8_t)n;
    send_msg(buf, (int)(sizeof(MonMsgHdr) + 8 + n * sizeof(MonState)), reliable, 0);
}

/* v4: species visual state (MK_VIS). Read from the fields the species' own post-tick writes; only
 * the ids whose state changed (or every 60 ticks) are sent. */
static const int k_tintIdx[12] = { 234, 235, 236, 231, 232, 233, 243, 244, 245, 246, 247, 248 };
static int vis_capture(uint8_t *a, MonVis *v)
{
    uint8_t *task = AT(uint8_t *, a, A_TASK), *model = AT(uint8_t *, a, A_MODEL);
    void *post = task ? AT(void *, task, T_POST_TICK) : NULL;
    int i;
    memset(v, 0, sizeof *v);
    if (!post || !model) return 0;
    if (s_okVisFn[VISF_PHASE] && post == RF4(MON_RVA_Boss_TickProgressive)) {
        uint8_t *ctx = AT(uint8_t *, a, A_AI_CTX);
        int32_t ph = ctx ? AT(int32_t, ctx, 184) : 0;
        v->phase = (uint8_t)(ph < 0 ? 0 : ph > 9 ? 9 : ph);
        v->flags |= MVF_PHASE;
    } else if (s_okVisFn[VISF_BONES] && post == RF4(MON_RVA_PostTick_BoneParts)) {
        const uint8_t *tab = (const uint8_t *)RF4(MON_RVA_BoneTable);
        for (i = 0; i < 14; i++)
            if ((AT(uint32_t, model, 0x51C + 4 * (tab[i] >> 5)) >> (tab[i] & 31)) & 1) v->bones |= (uint16_t)(1u << i);
        v->flags |= MVF_BONES;
    } else if (s_okVisFn[VISF_TINT] && post == RF4(MON_RVA_PostTick_MultiPartTint)) {
        for (i = 0; i < 12; i++) {
            float f = ((float *)model)[k_tintIdx[i]] * 255.0f;
            v->tint[i] = (uint8_t)(f < 0 ? 0 : f > 255 ? 255 : f + 0.5f);
        }
        v->flags |= MVF_TINT;
    }
    /* Stream both transitions: several bosses set this during their low-HP rage action. */
    if (AT(uint32_t, a, A_FLAGS) & 0x800) {
        v->flags |= MVF_SPIKE_VALID;
        if (AT(uint32_t, a, A_CONTROL) & 0x80000) v->flags |= MVF_SPIKE;
    }
    return v->flags != 0;
}

static void capture_vis(void)
{
    uint8_t buf[sizeof(MonMsgHdr) + MON_IDS * sizeof(MonVis)];
    MonVis *o = (MonVis *)(buf + sizeof(MonMsgHdr));
    int i, n = 0;
    for (i = 0; i < MON_IDS; i++) {
        Trk *t = &s_trk[i];
        MonVis v;
        if (!t->actor || t->killSent || t->gone || actor_gone(t->actor)) continue;
        if (!vis_capture(t->actor, &v)) { t->visSent = 0; continue; }
        v.id = (uint8_t)i;
        v.gen = t->gen;
        if (t->visSent && !memcmp(&v, &t->visLast, sizeof v) && s_tick - t->visAt < 60) continue;
        t->visLast = v;
        t->visSent = 1;
        t->visAt = s_tick;
        o[n++] = v;
    }
    if (!n) return;
    fill_hdr((MonMsgHdr *)buf, MK_VIS, MON_NOBODY, me_player());
    ((MonMsgHdr *)buf)->count = (uint8_t)n;
    send_msg(buf, (int)(sizeof(MonMsgHdr) + n * sizeof(MonVis)), 0, 0);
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
    for (i = MON_GATE_ID0; i < MON_BOSS_ID0; i++) {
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

/* ---------------------------------------------------------------- seal doors on a mirror (v9)
 * The seal doors (MonsterGate_TickSealDoorUntilClear +0x14E900 -> MonsterGate_TickSpawnUntilClearedThenSetFlag
 * +0x14EB20), the room-clear exit (RoomClear_DetectAndTriggerExitSequence +0xCCA00) and three more
 * readers (ScriptedAction08 +0x8D22D, World_DispatchInteractionEvent +0x1F76F2) take the room as clear
 * when KillAggregate_CountLiveTargets (+0x1E6130: gate slots 0..gate_mng +96 whose actor +0x238 has no
 * bit 4) + KillAggregate_CountActiveExclude141_142 (+0x1E60B0: the kill list) + event mng +1284 is 0,
 * and as 0xFFFF ("not clear") while gate_mng +100 (the countdown) is non-zero. A mirror's gates are not
 * in the gate slots, so a mirror's door opened once its mirrored monsters were dead while the
 * authority's gate still stood. The authority now sends its count (MonPresence.busy); a mirror whose
 * own count is 0 while the authority's is not holds +100 at 2 (as the maze hold does; with the spawn
 * request withheld the countdown changes nothing else: Encounter_TickMonsterSpawnSlots calls
 * ProcDungeon_SpawnRoomContentsByCellType either way). */
#define MON_RVA_KillAggregate_CountLiveTargets      0x1E6130
#define MON_RVA_KillAggregate_CountActiveExclude    0x1E60B0
typedef uint8_t (__fastcall *CountFn)(void);
static const uint8_t k_sigCountLive[10] = { 0x48,0x8B,0x0D,0xB1,0x4A,0xCB,0x00,0x32,0xC0,0x48 };
static const uint8_t k_sigCountKill[10] = { 0x48,0x83,0xEC,0x28,0x4C,0x8B,0x05,0x2D,0x4B,0xCB };
static int s_okDoor;
static int s_doorHold;

/* barrierkeep: an authority whose player fainted hands the place over before its warp (sf_leaving,
 * sf_leave_handoff). Player_DeathTickCallback (+0x17A440) is the fainted player's state tick: after a 90-frame
 * fade it calls Cutscene_StartDeathSequence (+0x13FCF0: g_deathSequenceActive +0xE94FD6 = 1, map task work +20
 * = the warp to map 132, or a game over in story 190..208); player actor +576 is its faint state (1 = fading,
 * 2 = warp started). The bytes below are its first 10; a mismatch leaves only the death-sequence flag. */
#define MON_RVA_Player_DeathTickCallback   0x17A440
#define MON_RVA_g_deathSequenceActive      0xE94FD6   /* u8 */
#define P_FAINT_STATE                      576        /* u8, player actor (Player_DeathTickCallback) */
static const uint8_t k_sigDeathTick[10] = { 0x48,0x89,0x5C,0x24,0x18,0x56,0x48,0x83,0xEC,0x50 };
static int s_okLeave;
int events_scene_spawns(void);   /* events.c (events.h): the scene running here spawns event actors */

static int leaving_now(void)
{
    uint8_t *p = party(0);
    int tick = s_okLeave && p && tick_of(p) == RF4(MON_RVA_Player_DeathTickCallback);
    return sf_leaving(tick, gsf(), tick ? AT(uint8_t, p, P_FAINT_STATE) : 0, RF4V(uint8_t, MON_RVA_g_deathSequenceActive) != 0);
}

/* this PC's room-clear count without the countdown rule (the game's own two counts + mng +1284) */
static int room_count_raw(void)
{
    uint8_t *gm = gate_mng(), *mng = RF4V(uint8_t *, MON_RVA_g_eventActorMng);
    int n;
    if (!s_okDoor || !gm || !mng) return 0;
    n = (int)((CountFn)RF4(MON_RVA_KillAggregate_CountLiveTargets))()
      + (int)((CountFn)RF4(MON_RVA_KillAggregate_CountActiveExclude))()
      + (int)AT(uint32_t, mng, 1284);
    return n > 254 ? 254 : n;
}
/* MonPresence.busy: the count as the doors see it (255 while the countdown runs) */
static uint8_t room_busy(void)
{
    uint8_t *gm = gate_mng();
    if (!s_okDoor || !gm || !mp_world_ready() || !field_ok()) return 0;
    return sf_busy_byte(AT(uint32_t, gm, GM_DELAY), room_count_raw());
}

static int peer_on_room(int p);
/* mirror, every field-ok tick after the stream and the KILLs of this tick were applied */
static void door_tick(void)
{
    uint8_t *gm = gate_mng();
    int p = s_streamFrom, fresh, want;
    fresh = p >= 0 && p < MON_PLAYERS && peer_on_room(p) && (s_peers[p].flags & MPF_AUTH);
    want = s_okDoor && gm && !s_echo && sf_door_hold(s_role == ROLE_MIRROR, fresh, fresh ? s_peers[p].busy : 0,
                                                     (s_role == ROLE_MIRROR && fresh) ? room_count_raw() : 1);
    if (want != s_doorHold) {
        s_doorHold = want;
        mp_log(want ? "monsters: room %u: nothing left here, but player %d's room is not clear yet (count %u): doors and room clear wait"
                    : "monsters: room %u: door wait over (player %d's count %u)", room_id(), p, fresh ? s_peers[p].busy : 0);
    }
    if (want && AT(uint32_t, gm, GM_DELAY) < 2) AT(uint32_t, gm, GM_DELAY) = 2;
}

static void send_presence_room(uint16_t room, uint32_t place, uint8_t flags)
{
    uint8_t buf[sizeof(MonMsgHdr) + sizeof(MonPresence)];
    MonPresence *p = (MonPresence *)(buf + sizeof(MonMsgHdr));
    uint8_t *cell = (room == room_id() && place == place_now()) ? cur_cell() : NULL;
    if (s_echo) return;
    fill_hdr_room((MonMsgHdr *)buf, MK_PRESENCE, MON_NOBODY, me_player(), room, place);
    memset(p, 0, sizeof *p);
    p->flags = flags;
    if (cell) p->cell = (uint8_t)(0x80 | (*cell & 0xF));
    p->stream = (uint8_t)(s_role == ROLE_AUTH ? me_player() : s_role == ROLE_MIRROR && s_streamFrom >= 0 ? s_streamFrom : 0xFF);
    p->busy = (flags & MPF_AUTH) ? room_busy() : 0;   /* v9: the mirrors' doors wait for it (door_tick) */
    mp_monster_send(0, buf, sizeof buf);
}

static uint8_t presence_flags(void)
{
    uint8_t f = 0;
    if (party(0) && actor_paused(party(0))) f |= MPF_PAUSED;
    if (s_away) f |= MPF_AWAY;
    if (s_role == ROLE_AUTH) f |= MPF_AUTH;
    if (s_role == ROLE_AUTH && s_spawned) f |= MPF_SPAWNED;
    if (s_role == ROLE_AUTH && s_okBoss && boss_tracked_any()) f |= MPF_BOSS;
    if (s_role == ROLE_AUTH && s_okBoss && s_bossDone && !boss_tracked_any()) f |= MPF_BOSSDONE;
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
    for (i = 1; i <= RB_N; i++) {
        uint8_t *now = (uint8_t *)puppet_actor(rb_peer(i)), *old = s_pup[i];
        if (now && i > PUPPET_MAX_PEERS) {
            /* v7: a companion puppet exists only while its player's puppet does (companions.c). One that
             * the player puppet rides (puppet_set_mount seats it: body +0x10 bit 0x4000, +0x108 = it) is
             * not offered: in the game the rider is the one monsters hit. companions.c despawns with task
             * flag 0x100 in companions_tick, which runs before this, so a despawned one is NULL here and
             * its pointers are scrubbed before the tick chain frees it. */
            uint8_t *c = (uint8_t *)companions_actor(rb_peer(i), rb_target(i) - 1);
            if (c && ((AT(uint32_t, now, A_FLAGS) & 0x4000) && AT(uint8_t *, now, A_HELD) == c)) c = NULL;
            now = (c && !task_dying(c)) ? c : NULL;
        }
        if (old && old != now) {
            /* only actors provably alive: this runs before trk_update, so an entry the reaper cleared in the
             * last tick chain (a task killed with flag 0x100 is freed in that frame) is still tracked here;
             * a reported one still in its slot (a boss's seconds-long defeat) is scrubbed too */
            for (k = 0; k < MON_IDS; k++)
                if (trk_in_slot(k)) scrub_actor(s_trk[k].actor, old);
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
 * against it; the pair callback forwards tracked monsters' AttackInfos and runs their body push).
 * v7: their companion puppets too: a party companion's body is ch0 like the player's
 * (Companion_FinalizeInPartyAllocStatsAndGauge +0x15AFD8: body +0x8A = 1), and companions.c gives the
 * puppet no registered volume of its own (render-sync post-tick). */
static void register_hurt_volumes(void)
{
    int i;
    for (i = 1; i <= RB_N; i++) {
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

/* a volume touched remote body i's hurt volume (inside HitTask_Tick; i as s_pup: v7 companion puppets
 * forward with MonHit.target = their party slot, so the owner's PC applies it to its real companion) */
static int auth_puppet_hit(uint8_t *a, uint8_t *b, int i)
{
    int slot = rb_peer(i);
    uint8_t buf[sizeof(MonMsgHdr) + sizeof(MonHit)];
    MonHit *h = (MonHit *)(buf + sizeof(MonMsgHdr));
    uint8_t *src = AT(uint8_t *, a, HV_OWNER), *owner, *puppet = AT(uint8_t *, b, HV_OWNER);
    int proj, id, victim;
    if (s_role != ROLE_AUTH) {
        /* v8, mirror PC: the puppets' volumes are registered here too, so a mirror's homing projectile
         * (Combat_FindNearestEnemyTo +0x138720 scans the frame's volumes) picks among the same players as
         * on the authority. A mirror's attack that reaches one ends there as it does on the authority
         * (counted, nothing applied: the real hit is the authority's); everything else is rejected. */
        if (AT(void *, a, HV_CB_ATTACKER) != RF4(MON_RVA_Combat_ResolveHit)) return 2;
        owner = resolve_owner(src, &proj);
        return (owner && mir_by_actor(owner)) ? 1 : 2;
    }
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
    h->target = (uint8_t)rb_target(i);
    if (h->target) h->target_char = (uint16_t)AT(uint32_t, puppet, A_CHAR);
    /* v8: effect grabs. Combat_ResolveHit (+0xA2A50, after Combat_ApplyDamageAndEffects, +0xA3850..+0xA38A0)
     * starts an action on the victim when the attack volume's owner is a projectile (flag 0x100) of char
     * 127 (bind: Action 93 twice), 270 (drain: Action 153) or 271 (drain: Action 154 with the caster).
     * The victim's PC replays the hit with the mirror as a non-projectile owner, so the char goes along. */
    if (src && (AT(uint32_t, src, A_FLAGS) & 0x100)) {
        uint32_t pc = AT(uint32_t, src, A_CHAR);
        if (pc == 127 || pc == 270 || pc == 271) h->proj_char = (uint16_t)pc;
    }
    fill_hdr((MonMsgHdr *)buf, MK_ATTACK, victim, me_player());
    send_msg(buf, sizeof buf, 1, 1);
    hit_feedback(src, a, b, puppet);
    if (h->target)
        mp_log("monsters: id %d hit player %d's companion %d (char %u; base %d, flags %X, serial %X)", id, victim, h->target,
               h->target_char, h->base_atk, h->atk_flags, h->serial);
    else
        mp_log("monsters: id %d hit player %d (base %d, flags %X, serial %X)", id, victim, h->base_atk, h->atk_flags, h->serial);
    return 1;
}

/* v4: a tracked monster started a grab-slam-throw (Actor_TickGrabSlamAndThrow, grabbed actor at +264)
 * on a puppet. The grab cannot run here (the victim's body is on its own PC, and the tick would move,
 * damage and throw the puppet), so it ends now the way the tick itself ends an invalid grab (+264 =
 * NULL, the +72 return callback), and the victim's PC gets the grab's outcome as one MK_ATTACK with
 * MHF_GRAB: the slam's damage (six pulses of rand(stats+16 + stats+28) + 1, as the tick computes it),
 * the throw's knockdown and the status procs the throw rolls. */
static void grab_scan(void)
{
    int i, k;
    if (!s_okGrab) return;
    for (i = 0; i < MON_IDS; i++) {
        Trk *t = &s_trk[i];
        uint8_t *a = t->actor, *v, *st, *pup;
        void *cb;
        if (!a || t->killSent || t->gone) continue;
        if (tick_of(a) != RF4(MON_RVA_Actor_TickGrabSlamAndThrow)) { t->grabbing = 0; continue; }
        v = AT(uint8_t *, a, A_HELD);
        for (k = 1, pup = NULL; k <= RB_N && !pup; k++) if (v && v == s_pup[k]) pup = v;   /* v7: or a companion puppet */
        if (!pup) continue;
        k--;
        if (!t->grabbing) {
            uint8_t buf[sizeof(MonMsgHdr) + sizeof(MonHit)];
            MonHit *h = (MonHit *)(buf + sizeof(MonMsgHdr));
            int32_t pulse = 1, lv;
            uint16_t pr;
            st = AT(uint8_t *, a, A_STATS);
            if (st) pulse = (AT(int32_t, st, 16) + AT(int32_t, st, 28)) / 2 + 1;
            lv = st ? AT(uint16_t, st, S_LEVEL) : 1;
            pr = (uint16_t)(16 * ((lv < 96 ? lv : 96) + 64));
            memset(h, 0, sizeof *h);
            h->id = (uint8_t)i;
            h->gen = t->gen;
            h->version = MON_VER;
            h->flags = MHF_GRAB;
            h->att_x = AT(int32_t, a, A_X);
            h->att_y = AT(int32_t, a, A_Y);
            h->anchor_x = (int16_t)(AT(int32_t, pup, A_X) >> 12);
            h->anchor_y = (int16_t)(AT(int32_t, pup, A_Y) >> 12);
            h->base_atk = 6 * pulse;
            h->kb_x = 0;
            h->kb_speed = 40960;                 /* the throw: +112 = 40960, +120 = -2048, z -8192 */
            h->launch = -12288;
            h->kb_strength = 0x200;
            h->proc[0] = h->proc[1] = h->proc[2] = pr;
            h->proc[4] = h->proc[5] = (uint16_t)(pr >> 1);
            h->serial = ++s_serial;
            /* v8: what the victim's PC needs to run the slam itself (grab_hold) */
            if (st) {
                uint32_t rg = (uint32_t)(AT(int32_t, st, 16) + AT(int32_t, st, 28));
                h->crit_q12 = (uint16_t)(rg > 0xFFFF ? 0xFFFF : rg);
            }
            if (AT(int32_t, a, A_SCALE) < 0) h->aux |= MHA_THROW_NEG;
            h->target = (uint8_t)rb_target(k);
            if (h->target) h->target_char = (uint16_t)AT(uint32_t, pup, A_CHAR);
            fill_hdr((MonMsgHdr *)buf, MK_ATTACK, player_of_slot(rb_peer(k)), me_player());
            send_msg(buf, sizeof buf, 1, 0);
            mp_log("monsters: id %d (char %u) grabbed player %d%s: grab forwarded as one hit (base %d), grab ended here",
                   i, t->chr, player_of_slot(rb_peer(k)), h->target ? "'s companion" : "", h->base_atk);
            t->grabbing = 1;
        }
        /* end it here (Actor_TickGrabSlamAndThrow's own invalid-target exit) */
        AT(uint8_t *, a, A_HELD) = NULL;
        AT(uint32_t, pup, A_CONTROL) &= ~0x24u;   /* in case the pull/slam step already marked the puppet */
        cb = AT(void *, a, A_CB_ANIM_END);
        if (cb) ((ActorFn)cb)(a);
    }
}

/* ---------------------------------------------------------------- threat split for bosses (bossaggro)
 * Session option OPT_BOSS_THREAT (options.c; interval OPTV_BOSS_THREAT_SECS), default off. Authority only:
 * the AI runs only there, a mirror follows its stream (position, animation, HP), so nothing here changes
 * what is sent and no mirror can disagree. Bosses only: the tracked ids 12..15 (boss_candidate: char
 * 200..253 with the boss-class flag 0x800).
 *
 * How a boss keeps its target in the game (RF4S.exe, read-only): an event boss gets its AIBN task in wild
 * mode (EventActorMng_Tick +0x1D3921 passes mode 1: ctx +0x28 bit 3; a maze boss takes its spawn
 * descriptor's mode byte, Actor_SpawnFromSpawnDescriptor +0x1E93BD; a non-wild context is left alone), and a boss's
 * sight range 0 becomes 0xFFFF (MonsterScript_SpawnTaskAndLoadScript +0x1C6120), so it notices the
 * closest party actor at any distance. Monster_TickValidateOrAcquireTarget (+0x1CA570) keeps a held
 * target (ctx +8) until it dies, hides (0x10000000) or faints; it re-picks the closest only every 64 ticks
 * and only while this PC has more than one party actor (+0x1CA666..+0x1CA6E7: g_playerActor and the two
 * companion slots), and only when the actor's action state (+0x1CC) is below 2. A hit sets the attacker
 * as the target only when there is none (Combat_AssignAttackerAndSuspendAi +0x1C6510). The other players'
 * puppets are no party actors, so on the authority a boss stays on whoever it noticed first.
 *
 * With the option on, every ~N seconds (randomised) a tracked boss rolls a new target among the eligible
 * candidates in its fight: this PC's player and companions (g_playerActor[0..2]) and every remote body
 * pick_target_hook offers (player and companion puppets, s_pup), weighted by the damage each dealt to the
 * boss recently and by closeness (bossaggro.h). The new target is written into ctx +8 only at a moment the
 * game itself re-targets: a held target, no scripted action running (ctx +0x3F block_state 0), not busy
 * (ctx flags 0x40 / 0x1000 / 0x40000000 clear, Npc_IsBusyOrInaccessible false), action state below 2 and
 * none of the four attack ticks Monster_TickValidateOrAcquireTarget itself waits for (+0x1CA6F5..+0x1CA739);
 * no script reset, the movers and turn opcodes read ctx +8 every tick. Until the next roll the choice is
 * kept against the game's own 64-tick closest re-pick (ba_keep in pick_target_hook). Whenever the game
 * drops or replaces the target itself (dead, hidden, fainted, a script reset after a stagger) the hold
 * ends and the game's choice stands until the next roll. Never chosen: a fainted, stunned, hidden, dying
 * or scene-busy player (puppet_flags PST_* for remote players), a remote player whose presence is not on
 * this place or says its world is paused (MPF_PAUSED: a menu), a companion a player rides. */
#define MON_RVA_Actor_TickAttackAnimType1        0x161540  /* attack ticks Monster_TickValidateOrAcquireTarget waits for */
#define MON_RVA_Actor_TickAttackAnimType2        0x161C10
#define MON_RVA_Actor_TickAnimAndCustomCallback  0x15D3D0
#define MON_RVA_Monster_TickValidateOrAcquireTarget 0x1CA570   /* the target rules copied above (ctx +8, +0x3F, actor +0x1CC) */
#define CTX_BLOCK_STATE  0x3F       /* u8: 1 / 3 while a scripted action runs (the runner skips the target tick) */
#define CTXF_BUSY_ANY    (0x40u | 0x1000u | 0x40000000u)   /* busy reset pending / VM skipped */
#define BA_N             (3 + RB_N)  /* candidates: g_playerActor[0..2], then s_pup[1..RB_N] */
#define BA_BOSSES        (MON_IDS - MON_BOSS_ID0)
static const struct { uint32_t rva; uint8_t b[10]; const char *name; } s_sigBa[] = {
    { MON_RVA_Actor_TickAttackAnimType1,        {0x48,0x89,0x5C,0x24,0x08,0x57,0x48,0x83,0xEC,0x20}, "Actor_TickAttackAnimType1" },
    { MON_RVA_Actor_TickAttackAnimType2,        {0x40,0x53,0x48,0x83,0xEC,0x20,0xF7,0x81,0x38,0x02}, "Actor_TickAttackAnimType2" },
    { MON_RVA_Actor_TickAnimAndCustomCallback,  {0x0F,0xB7,0x91,0xD4,0x00,0x00,0x00,0x4C,0x8B,0xC1}, "Actor_TickAnimAndCustomCallback" },
    { MON_RVA_Monster_TickValidateOrAcquireTarget, {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x74,0x24,0x10}, "Monster_TickValidateOrAcquireTarget" },
    { MON_RVA_Actor_TickGrabSlamAndThrow,       {0x48,0x89,0x6C,0x24,0x20,0x56,0x48,0x81,0xEC,0xA0}, "Actor_TickGrabSlamAndThrow" },
    { MON_RVA_Npc_IsBusyOrInaccessible,         {0x48,0x8B,0x01,0x48,0x8B,0x48,0x38,0x48,0x8D,0x05}, "Npc_IsBusyOrInaccessible" },
};
typedef struct {
    uint8_t *actor;            /* the boss this entry belongs to (an id's new actor starts a fresh entry) */
    int32_t  lastHp;
    uint32_t dmg[BA_N];        /* recent damage per candidate slot (decayed once a second) */
    uint32_t due;              /* s_tick of the next roll (0 = not scheduled) */
    uint8_t *held;             /* the target the last roll chose (kept until the next roll) */
} BaBoss;
static BaBoss   s_ba[BA_BOSSES];
static int      s_okBa;          /* the functions above verified */
static uint32_t s_baRng;
static int      s_baOn = -1;     /* last logged state of the option */

static uint8_t *ba_cand(int k) { return k < 3 ? party(k) : s_pup[k - 2]; }

/* a candidate the boss may be given now (k as ba_cand); companion = not a player */
static int ba_eligible(int k, uint8_t *a, int *companion)
{
    uint8_t *node, *me = party(0);
    *companion = k == 1 || k == 2 || k - 2 > PUPPET_MAX_PEERS;
    if (!a || task_dying(a) || actor_gone(a) || !AT(void *, a, A_STATS)) return 0;
    if (AT(uint32_t, a, A_FLAGS) & 0x10000000) return 0;                 /* hidden: the game's own rule */
    node = AT(uint8_t *, a, A_NODE);
    if (node && (AT(uint32_t, node, N_FLAGS) & 1)) return 0;            /* not drawn here */
    if (k < 3) {
        if (hp_of(a) <= 0 || ((ActorU16Fn)RF4(MON_RVA_Npc_IsBusyOrInaccessible))(a)) return 0;   /* fainted, knocked about */
        if (k && me && (AT(uint32_t, me, A_FLAGS) & 0x4000) && AT(uint8_t *, me, A_HELD) == a) return 0;   /* ridden */
    } else {
        int f = puppet_flags(rb_peer(k - 2)), p = player_of_slot(rb_peer(k - 2));
        if (f < 0 || !(f & PST_IN_FIELD) || (f & PST_BUSY)) return 0;
        /* on this place by its presence, and its world not paused (a menu, a scene: MPF_PAUSED) */
        if (!s_echo && (!peer_on_room(p) || (s_peers[p].flags & MPF_PAUSED))) return 0;
        /* the player itself: not while its own PC has it fainted, stunned or hidden (the death tick is one
         * of Npc_IsBusyOrInaccessible's ticks, PST_STUNNED); its companion puppet only needs the player here */
        if (!*companion && (f & (PST_STUNNED | PST_HIDDEN))) return 0;
    }
    return 1;
}

/* the boss entry of tracked id, (re)started for its current actor; NULL when id is no live boss here */
static BaBoss *ba_entry(int id, uint8_t **out)
{
    Trk *t = &s_trk[id];
    BaBoss *b = &s_ba[id - MON_BOSS_ID0];
    if (!t->actor || t->killSent || !trk_in_slot(id) || actor_gone(t->actor)) { memset(b, 0, sizeof *b); return NULL; }
    if (b->actor != t->actor) { memset(b, 0, sizeof *b); b->actor = t->actor; b->lastHp = hp_of(t->actor); }
    *out = t->actor;
    return b;
}

/* HP lost since the last look goes to whoever +0x120 (last attacker, Combat_ResolveHit) is. Called before
 * and after the remote hits are applied (run_queue), so this PC's own hits (in the last tick chain) and the
 * forwarded ones (owner = the puppet) are told apart. */
static void ba_sample(void)
{
    int id, k;
    if (!s_okBa || !options_get(OPT_BOSS_THREAT)) return;
    for (id = MON_BOSS_ID0; id < MON_IDS; id++) {
        uint8_t *a, *la;
        BaBoss *b = ba_entry(id, &a);
        int32_t hp;
        if (!b) continue;
        hp = hp_of(a);
        if (hp < b->lastHp) {
            la = AT(uint8_t *, a, A_LAST_ATTACKER);
            for (k = 0; la && k < BA_N; k++)
                if (ba_cand(k) == la) { b->dmg[k] += (uint32_t)(b->lastHp - hp); break; }
        }
        b->lastHp = hp;
    }
}

/* a moment the game itself would re-target at (the header comment) */
static int ba_safe(uint8_t *a, uint8_t *ctx, int id)
{
    void *tk = tick_of(a);
    if (!AT(uint8_t *, ctx, CTX_TARGET) || AT(uint8_t, ctx, CTX_BLOCK_STATE)) return 0;
    if (AT(uint32_t, ctx, CTX_FLAGS) & CTXF_BUSY_ANY) return 0;
    if (AT(uint32_t, a, A_ANIM_ORD) >= 2 || s_trk[id].grabbing) return 0;
    if (tk == RF4(MON_RVA_Actor_TickAttackAnimType1) || tk == RF4(MON_RVA_Actor_TickAttackAnimType2)
        || tk == RF4(MON_RVA_Actor_TickAnimAndCustomCallback) || tk == RF4(MON_RVA_Actor_TickGrabSlamAndThrow)) return 0;
    return !((ActorU16Fn)RF4(MON_RVA_Npc_IsBusyOrInaccessible))(a);
}

static const char *ba_who(int k, char *buf, int n)
{
    if (k == 0) snprintf(buf, n, "player %d (here)", me_player());
    else if (k < 3) snprintf(buf, n, "companion %d (here)", k);
    else if (k - 2 <= PUPPET_MAX_PEERS) snprintf(buf, n, "player %d", player_of_slot(k - 2));
    else snprintf(buf, n, "player %d's companion %d", player_of_slot(rb_peer(k - 2)), rb_target(k - 2));
    return buf;
}

/* every tick on the authority, after the remote hits */
static void ba_tick(void)
{
    int on = s_okBa && options_get(OPT_BOSS_THREAT), id, k, i;
    if (on != s_baOn) {
        if (s_okBa) mp_log("monsters: boss threat split %s (a roll about every %d s)", on ? "on" : "off",
                           ba_secs_clamp(options_value(OPTV_BOSS_THREAT_SECS)));
        s_baOn = on;
        memset(s_ba, 0, sizeof s_ba);
        if (!s_baRng) s_baRng = GetTickCount() ^ (s_tick * 2654435761u);
    }
    if (!on) return;
    ba_sample();
    for (id = MON_BOSS_ID0; id < MON_IDS; id++) {
        uint8_t *a, *ctx, *cur, *cands[BA_N];
        BaCand c[BA_N];
        int n = 0, slot[BA_N], secs = options_value(OPTV_BOSS_THREAT_SECS);
        BaBoss *b = ba_entry(id, &a);
        if (!b) continue;
        if (s_tick % BA_TICKS_SEC == 0) for (k = 0; k < BA_N; k++) b->dmg[k] = ba_decay(b->dmg[k]);
        ctx = AT(uint8_t *, a, A_AI_CTX);
        if (!ctx || AT(uint8_t *, ctx, CTX_ACTOR) != a || !(AT(uint32_t, ctx, CTX_FLAGS) & CTXF_WILD)) { b->held = NULL; continue; }
        cur = AT(uint8_t *, ctx, CTX_TARGET);
        if (b->held && cur != b->held) b->held = NULL;          /* the game dropped or replaced it: its choice stands */
        if (!b->due) b->due = s_tick + ba_next_delay(secs, ba_rand(&s_baRng));
        if ((int32_t)(s_tick - b->due) < 0) continue;
        if (!ba_safe(a, ctx, id)) {
            if ((int32_t)(s_tick - b->due) > BA_WAIT_MAX) b->due = 0;   /* no window: roll again later */
            continue;
        }
        for (k = 0; k < BA_N; k++) {
            uint8_t *p = ba_cand(k);
            int comp;
            if (!ba_eligible(k, p, &comp)) continue;
            for (i = 0; i < n && cands[i] != p; i++) {}
            if (i < n) continue;                                  /* the echo test can show one body twice */
            cands[n] = p; slot[n] = k;
            c[n].dist = dist_units(a, p);
            c[n].dmg = b->dmg[k];
            c[n].current = (uint8_t)(p == cur);
            c[n].companion = (uint8_t)comp;
            n++;
        }
        b->due = 0;                                               /* rescheduled from now */
        if (n < 2) continue;                                      /* nobody to switch to */
        k = ba_pick(c, n, ba_rand(&s_baRng));
        if (k < 0) continue;
        b->held = cands[k];
        if (cands[k] != cur) {
            char w[48];
            AT(uint8_t *, ctx, CTX_TARGET) = cands[k];
            mp_log("monsters: boss id %d (char %u) now targets %s (%u units, recent damage %u; %d candidates)",
                   id, s_trk[id].chr, ba_who(slot[k], w, sizeof w), c[k].dist, c[k].dmg, n);
        }
    }
}

/* pick_target_hook: while a roll's choice is still the boss's target, the game's 64-tick closest re-pick
 * (the held-target call at +0x1CA6E7) keeps it. Returns 1 with *best = the held target. */
static int ba_keep(uint8_t *ctx, uint8_t *me, void **best)
{
    int id = trk_id_of(me), comp, k;
    BaBoss *b;
    uint8_t *held;
    if (!s_okBa || !options_get(OPT_BOSS_THREAT) || id < MON_BOSS_ID0 || id >= MON_IDS) return 0;
    b = &s_ba[id - MON_BOSS_ID0];
    held = b->held;
    if (b->actor != me || !held || AT(uint8_t *, ctx, CTX_TARGET) != held) return 0;
    for (k = 0; k < BA_N; k++) if (ba_cand(k) == held) break;
    if (k == BA_N || !ba_eligible(k, held, &comp)) { b->held = NULL; return 0; }   /* gone or no longer fit */
    *best = held;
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
    if (ba_keep(ctx, me, (void **)&best)) return best;   /* bossaggro: a roll's choice is kept until the next roll */
    scene = RF4V(uint8_t *, MON_RVA_g_currentScene);
    if (scene && AT(uint8_t, scene, 4) && AT(uint8_t, scene, 4) != 7) return best;   /* as the original */
    stats = AT(uint8_t *, me, A_STATS);
    if (!stats) return best;
    sight = AT(uint16_t, stats, S_SIGHT);
    if (sight == 0xFFFF) sight = 0xFFFFFFFFu;
    fov = AT(uint16_t, stats, S_FOV);
    bestD = best ? dist_units(me, best) : sight;
    /* v7: companion puppets (i > 3) by the same law: the original tests g_playerActor[1..2] like slot 0
     * (flag 0x10000000, sight, FOV, moving or near); its scene rule (type 0 or 7 for companions) is the
     * test above */
    for (i = 1; i <= RB_N; i++) {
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

/* v4: Combat_ResolveHit's early rejections (+0xA2A50, in its order) for a log line that says why a
 * forwarded hit did not land. Only reads fields; the call itself decides. */
static const char *hit_reject_reason(uint8_t *atk, uint8_t *m, uint8_t *p)
{
    uint8_t *ms = AT(uint8_t *, m, A_STATS);
    uint32_t mf = AT(uint32_t, m, A_FLAGS);
    if (actor_paused(p)) return "the attacker's task pool is paused";
    if (task_dying(p) || task_dying(m)) return "attacker or monster dying";
    if ((AT(uint32_t, p, A_CONTROL) | AT(uint32_t, m, A_CONTROL)) & 0x20) return "control 0x20 (untouchable) on the monster";
    if (!(mf & 0x10000) && AT(int32_t, m, A_Z) < -180224) return "the monster is more than 44 units up (no 0x10000)";
    if (AT(uint32_t, atk, AI_FLAGS) & 0x100) return "attack flag 0x100 (hits players only)";
    if (ms && (AT(uint32_t, ms, S_STATUS) & 0x20) && AT(int32_t, atk, AI_BASE) >= 0) return "status 0x20 (invulnerable: intro, phase or defeat)";
    if (AT(int16_t, m, A_EVENT_SLOT) >= 0 && !(AT(uint32_t, p, A_FLAGS) & 0x10201)
        && !((AT(uint32_t, p, A_FLAGS) & 0x8000) && AT(uint8_t *, p, A_HELD)))
        return "event-spawned (+486 >= 0): the attacker must be a player or companion";
    if (AT(uint16_t, m, A_IFRAMES)) return "hit invulnerability frames (+164)";
    return "a later rule (incapacitated tick, held item, scene type)";
}

/* authority: apply a remote player's hit on tracked monster h->id with Combat_ResolveHit, the
 * attacker's puppet dressed as the attacker (pvp.c's victim-side method). 1 = finished. */
static int apply_player_hit(const InHit *e)
{
    const MonHit *h = &e->h;
    Trk *t = (h->id < MON_IDS) ? &s_trk[h->id] : NULL;
    uint8_t *m, *p, *pstats, *body;
    uint8_t snapA[ACTOR_BYTES], snapS[STATS_BYTES];
    int32_t hp0, hp1, dx, dy, ox, oy;
    int64_t rc;
    if (!t || !t->actor || t->killSent || t->gone || t->gen != h->gen || h->version != MON_VER || s_role != ROLE_AUTH) {
        send_result(e->from, h, MRF_DROPPED, 0, 0);
        return 1;
    }
    if (!field_ok()) return 0;
    m = t->actor;
    p = (uint8_t *)puppet_actor(slot_of_player(e->from));
    if (!p || task_dying(p) || actor_paused(p)) return 0;
    body = AT(uint8_t *, m, A_BODY_VOL);
    if (!body || actor_gone(m) || hp_of(m) <= 0) { send_result(e->from, h, MRF_DROPPED, 0, 0); return 1; }
    /* the hit's origin: the player puppet, or for a companion's hit (target 1 / 2 = the sender's
     * g_playerActor[1] / [2]) that companion's puppet when it is here. Combat_ResolveHit pushes the
     * victim away from its attacker's +0x58/+0x5C (the Math_Atan2_Q12 of the knockback), so the dressed
     * player puppet stands at the companion's spot during the call (the snapshot puts it back). */
    ox = AT(int32_t, p, A_X);
    oy = AT(int32_t, p, A_Y);
    if ((h->flags & MHF_COMPANION) && (h->target == 1 || h->target == 2)) {
        uint8_t *c = (uint8_t *)companions_actor(slot_of_player(e->from), h->target - 1);
        if (c && !task_dying(c)) { ox = AT(int32_t, c, A_X); oy = AT(int32_t, c, A_Y); }
    }
    dx = (ox - AT(int32_t, m, A_X)) >> 12;
    dy = (oy - AT(int32_t, m, A_Y)) >> 12;
    if (dx < -400 || dx > 400 || dy < -400 || dy > 400) { send_result(e->from, h, MRF_DROPPED, 0, 0); return 1; }

    volume_from_hit(h, p);
    pstats = AT(uint8_t *, p, A_STATS);
    memcpy(snapA, p, sizeof snapA);
    if (pstats) memcpy(snapS, pstats, sizeof snapS);
    AT(uint32_t, p, A_FLAGS) = 8;                    /* human, not player: no XP-on-hit, no player-only branches */
    /* v4: an event-spawned monster (+486 >= 0: every event boss) or chars 273..275 / 301..303 only take
     * hits whose attacker resolves to a player, companion or 0x10000 actor. Combat_ResolveHit resolves
     * an attacker with flag 0x8000 through its +264 owner pointer (as a rider's mount), so the dressed
     * puppet names this PC's own player as its owner: the check passes, nothing else reads it, and the
     * damage, knockback, aggro and last-attacker (+288 = the puppet) stay the puppet's. */
    if ((AT(int16_t, m, A_EVENT_SLOT) >= 0 || (uint32_t)(AT(uint32_t, m, A_CHAR) - 273) <= 2
         || (uint32_t)(AT(uint32_t, m, A_CHAR) - 301) <= 2) && party(0)) {
        AT(uint32_t, p, A_FLAGS) = 8 | 0x8000;
        AT(uint8_t *, p, A_HELD) = party(0);
    }
    AT(uint32_t, p, A_CONTROL) &= ~0x40000020u;
    if (h->flags & MHF_OWNER_BOOST) AT(uint32_t, p, A_MISC) |= 0x10000; else AT(uint32_t, p, A_MISC) &= ~0x10000u;
    AT(int32_t, p, A_Z) = 0;
    AT(int32_t, p, A_X) = ox;
    AT(int32_t, p, A_Y) = oy;
    if (pstats) {
        memset(s_acc, 0, sizeof s_acc);
        AT(uint32_t, s_acc, 8) = h->acc_bits;
        AT(int32_t, pstats, S_CRIT) = h->crit_q12;
        AT(void *, pstats, S_ACCESSORY) = s_acc;
    }
    hp0 = hp_of(m);
    s_procMask = 0;
    s_procCap = s_okProcXp;
    rc = ((ResolveFn)RF4(MON_RVA_Combat_ResolveHit))(s_atk, body);
    s_procCap = 0;
    hp1 = hp_of(m);
    {
        const char *why = rc ? hit_reject_reason(s_atk, m, p) : NULL;   /* before the puppet is restored */
        memcpy(p, snapA, sizeof snapA);
        if (pstats) memcpy(pstats, snapS, sizeof snapS);
        /* m +288 (last attacker) now points at the puppet: killer_of() reads it, puppets_update() scrubs it */
        if (hp1 <= 0 && hp0 > 0) t->killer = (uint8_t)e->from;
        /* v8: a companion's hit credits nobody (the game credits only a player attacker) */
        s_resultProcs = (h->flags & MHF_COMPANION) ? 0 : s_procMask;
        send_result(e->from, h, (uint8_t)(MRF_APPLIED | (hp1 <= 0 ? MRF_KILLED : 0)), hp0 - hp1, 0);
        s_resultProcs = 0;
        mp_log("monsters: player %d hit id %d (char %u%s): %s%s%s, HP %d -> %d (base %d)", e->from, h->id, t->chr,
               t->boss ? ", boss" : "", rc ? "rejected" : "applied", why ? ": " : "", why ? why : "", hp0, hp1, h->base_atk);
    }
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

/* True when this room already has a live shared copy of this boss. A late joiner's
 * deferred intro must not spawn a second local copy while its mirror is active. */
int monsters_has_boss_char(uint32_t chr)
{
    int i;
    if (!s_ok || !boss_char(chr)) return 0;
    for (i = 0; i < MAX_MIR; i++) {
        Mir *m = &s_mir[i];
        if (m->actor && m->boss && !m->released && !m->parked && m->chr == chr
            && !actor_gone(m->actor) && hp_of(m->actor) > 0) return 1;
    }
    for (i = MON_BOSS_ID0; i < MON_IDS; i++) {
        Trk *t = &s_trk[i];
        if (t->actor && t->boss && !t->gone && !t->killSent && t->chr == chr
            && hp_of(t->actor) > 0) return 1;
    }
    return 0;
}

/* puppet.c: the carried-player state names a shared monster by id + generation, never by a process-local
 * actor pointer. A mirror resolves to itself; the authority resolves the same key to its tracked actor. */
int monsters_carrier_key(const void *actor, uint8_t *id, uint8_t *gen)
{
    int i;
    Mir *m;
    if (!s_ok || !actor || !id || !gen) return 0;
    for (i = 0; i < MON_IDS; i++) {
        Trk *t = &s_trk[i];
        if (t->actor == actor && !t->killSent && !t->gone) {
            *id = (uint8_t)i; *gen = t->gen;
            return 1;
        }
    }
    m = mir_by_actor((const uint8_t *)actor);
    if (m && !m->released && !m->parked && m->id >= 0 && m->id < MON_IDS) {
        *id = (uint8_t)m->id; *gen = m->gen;
        return 1;
    }
    return 0;
}

void *monsters_carrier_actor(uint8_t id, uint8_t gen)
{
    Mir *m;
    Trk *t;
    if (!s_ok || id >= MON_IDS) return NULL;
    m = mir_live(id);
    if (m && m->gen == gen && m->actor && !actor_gone(m->actor)) return m->actor;
    t = &s_trk[id];
    if (t->actor && t->gen == gen && !t->killSent && !t->gone) return t->actor;
    return NULL;
}

/* requests.c: is this actor one of this PC's mirrors (alive or killed and not destroyed yet)? Its
 * defeat cleanup is a copy of the authority's kill. */
int monsters_is_mirror_actor(const void *actor) { return mir_by_actor((const uint8_t *)actor) != NULL; }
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

static void icon_release(uint8_t *a)
{
    uint8_t *w = AT(uint8_t *, a, A_ICON), *wn;
    if (!w) return;
    AT(uint32_t, w, W_FLAGS) |= 4;
    if ((wn = AT(uint8_t *, w, W_NODE)) != NULL) AT(uint32_t, wn, N_FLAGS) |= 1;
    AT(uint8_t *, a, A_ICON) = NULL;
}

/* index of the lowest set bit (the popcount((b & -b) - 1) of the exe) */
static uint32_t low_bit(uint32_t b) { uint32_t i = 0; if (!b) return 0; while (!(b & 1)) { b >>= 1; i++; } return i; }

/* v5: the status-condition icon over a mirror, as Actor_TickStatusConditionDamageAndIcon (+0xA5440)
 * draws it from Actor_PostTickEnvironmentalAndStatusDamage (+0xA0530) while actor +0xB4 & 0x7F is set:
 * icon sheet 2246 (Sprite_SpawnFromItemId, a child of the actor's task, so it dies with it), frame =
 * the condition, every 64 frames the next one when several are set, bobbing above the head; hidden
 * while the pool is paused, the actor is dying, the player camera runs or +0x234 bits 8..9 count down.
 * Only the drawing is copied: the poison HP loss, cold RP drain, sleep knockdown and faint of that
 * function never run on a mirror (HP comes from the stream). */
static void status_icon(Mir *m, uint8_t *a)
{
    uint8_t *w = AT(uint8_t *, a, A_ICON), *wn, *mt, *gm = RF4V(uint8_t *, MON_RVA_g_gameMainTask);
    uint32_t ail = AT(uint32_t, a, A_AILMENTS) & 0x3F, frame = 0;   /* the main task's frame counter (work +0) */
    int32_t camx = 0, camy = 0, x, y, hh;
    if (gm && AT(uint32_t *, gm, T_WORK)) frame = *AT(uint32_t *, gm, T_WORK);
    if (tick_of(a) == RF4(MON_RVA_Actor_TickPendingDestroyCountdown) || task_dying(a)) { icon_release(a); return; }
    if (!ail) { icon_release(a); return; }   /* the post-tick's "no condition" branch */
    if (!w) {
        uint32_t args[5] = { 2246, 0, 0, 0, 0x50 };
        uint8_t *sig = AT(uint8_t *, a, A_SIGNAL);
        if (AT(uint32_t, a, A_CONTROL) & 0x40000000) return;
        w = ((SpriteSpawnFn)RF4(MON_RVA_Sprite_SpawnFromItemId))(AT(void *, a, A_TASK), args, 0);
        if (!w) return;
        if ((wn = AT(uint8_t *, w, W_NODE)) != NULL) { AT(float, wn, 0x324) = 0.3125f; AT(float, wn, 0x328) = 1.0f / 3.0f; }
        AT(uint8_t *, a, A_ICON) = w;
        AT(uint32_t, w, W_FRAME) = low_bit(ail);
        if (sig && AT(int32_t, sig, 0xD8) < 0 && (wn = AT(uint8_t *, w, W_NODE)) != NULL) { AT(float, w, W_DEPTH) = 35.0f; AT(float, wn, 0x58) = 35.0f; }
    }
    wn = AT(uint8_t *, w, W_NODE);
    if (actor_paused(a) || (AT(uint32_t, a, A_CONTROL) & 0x40000000) || m->hidden
        || ((U16Fn)RF4(MON_RVA_Game_IsPlayerCameraTickActive))() || (AT(uint32_t, a, A_ICON_HOLD) & 0x300)) {
        uint32_t h = AT(uint32_t, a, A_ICON_HOLD);
        if (wn) AT(uint32_t, wn, N_FLAGS) |= 1;
        if (h & 0x300) AT(uint32_t, a, A_ICON_HOLD) = (h & ~0x300u) | ((((h >> 8) - 1) << 8) & 0x300);
        return;
    }
    if (!(frame & 0x3F)) {
        if (!(ail & (ail - 1))) AT(uint32_t, w, W_FRAME) = low_bit(ail);
        else {
            int n;
            for (n = 0; n < 7; n++) {
                uint32_t f = AT(uint32_t, w, W_FRAME) + 1;
                AT(uint32_t, w, W_FRAME) = f > 6 ? 0 : f;
                if (ail & (1u << AT(uint32_t, w, W_FRAME))) break;
            }
        }
    }
    if ((mt = RF4V(uint8_t *, MON_RVA_g_currentMapTask)) != NULL && (mt = AT(uint8_t *, mt, T_WORK)) != NULL) {
        camx = AT(int32_t, mt, 0x2C);
        camy = AT(int32_t, mt, 0x30);
    }
    x = (AT(int32_t, a, A_X) >> 12) - camx + AT(int32_t, a, A_ICON_DX);
    y = ((AT(int32_t, a, A_Y) + AT(int32_t, a, A_Z)) >> 12) - AT(int32_t, a, A_ICON_LIFT) - camy - 12
        + (*(const int16_t *)((const uint8_t *)RF4(MON_RVA_g_sinCosTableQ12) + ((frame & 0x3F) << 8)) >> 11)
        + AT(int32_t, a, A_ICON_DY);
    hh = AT(uint16_t, a, A_HEAD_H);
    y += ((ActorU16Fn)RF4(MON_RVA_Actor_IsKnockoutPose))(a) ? (hh >> 2) - hh : -hh;
    ((WidgetPosFn)RF4(MON_RVA_Widget_SetPosition))(w, x, y);
    if (wn) AT(uint32_t, wn, N_FLAGS) &= ~1u;
}

/* post-tick: render sync only (no physics, status damage or hit-volume registration); v5: the
 * status-condition icon */
static void __fastcall mir_posttick(void *actor)
{
    uint8_t *a = (uint8_t *)actor, *node = AT(uint8_t *, a, A_NODE);
    Mir *m;
    if (AT(uint32_t, a, A_MISC) & 4) return;
    if (!node) return;
    ((ActorFn)RF4(MON_RVA_Actor_SyncSceneNodeTransformAndAnim))(actor);
    m = mir_by_actor(a);
    if (m && m->hidden && !m->released) AT(uint32_t, node, N_FLAGS) |= 1;
    if (m && s_okIcon) status_icon(m, a);
}

/* v4: a party actor carried by this mirror (carry grab) must not keep a pointer to it: with +272
 * NULL Actor_TickWhileCarriedByMount releases it on its next tick (its own exit path) */
static void drop_carrier(const uint8_t *actor)
{
    int i;
    for (i = 0; i < 3; i++) {
        uint8_t *p = party(i);
        if (p && AT(uint8_t *, p, A_CARRIER) == actor) AT(uint8_t *, p, A_CARRIER) = NULL;
    }
}

static void __fastcall mir_destroy(void *actor, void *arg)
{
    Mir *m = mir_by_actor((uint8_t *)actor);
    /* an entry reclaimed by mir_free (or lost) falls back to the default actor destroy */
    DestroyFn orig = (m && m->origDestroy) ? m->origDestroy : (DestroyFn)RF4(MON_RVA_Actor_DestroyAndFreeResources);
    puppet_shadow_forget(actor);   /* the shadow list is not emptied while the pool is paused (puppet.h) */
    hps_forget((uint8_t *)actor);  /* hpscale: freed (the address may be reused) */
    lvs_forget((uint8_t *)actor);  /* lvlscale: the same */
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
    {   /* hpscale: +8 - +0x1A4 = the HP bonuses Actor_RecomputeStats adds (hp_rebase); a mirror is never scaled */
        uint8_t *st = AT(uint8_t *, m->actor, A_STATS);
        if (st) { m->natExtra = AT(int32_t, st, S_HP_MAX) - AT(int32_t, st, S_BASE_HP); m->natSaved = 1; }
        hps_note(m->actor, 0);
    }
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
    /* an AI script task started on the actor after it became a mirror (a scene op on a bound copy, op 183's
     * script) would drive it here: AI ops spawn minions into the kill list, alerts, effects. Parked like
     * the original one; promote_restore restarts the newest (its work is the actor's ctx) */
    if (s_okAdopt) {
        uint8_t *st = child_task(task, RF4(MON_RVA_MonsterScript_RunnerTick), NULL);
        if (st) { AT(void *, st, T_TICK) = (void *)mir_noop; m->scriptTask = st; }
    }
    /* skip the camera-range test: Actor_PreTickFrameCleanupAndDecay destroys an actor that is outside
     * the range (0x20000000) with its +56 timer at 0 and no control 0x200 */
    AT(uint32_t, m->actor, A_CONTROL) |= 0x40;
}

/* removed without a death (DESPAWN, other stream, role change): the game's destroy, no fx, no rewards */
static void promote_restore(Mir *m, uint8_t *leader);
static void mir_remove(Mir *m, const char *why)
{
    if (!m->actor || m->released) return;
    if (m->bound && !actor_gone(m->actor)) {
        /* this PC's own event boss: it becomes real again (its event still waits for it) */
        int id = m->id;
        promote_restore(m, m->actor);
        memset(m, 0, sizeof *m);
        mp_log("monsters: own boss of id %d is real again (%s)", id, why);
        return;
    }
    m->released = 1;
    drop_carrier(m->actor);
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
/* a boss's KILL: the game's own boss defeat on this PC's actor (Actor_OnHitDispatchKnockbackOrDefeat's
 * HP <= 0 path): defeat anim, BGM stop, Monster_TickBossDefeatExplosionSequence -> Actor_OnDefeatedCleanup
 * (XP, drops, boss flags) or, with actor flag 0x10000, this PC's own defeat event. The mirror entry
 * (and mir_destroy) stays until the destroy; the AI script task stays parked. */
/* Returns 1 = the explosion runs, 2 = the story path took it (Boss_BeginDefeatSequence for 239 / 236 in
 * room 347 with the matching story state heals the boss and queues the story event instead), 0 = nothing
 * done. Chars 240 / 248 force-defeat every other kill-list entry inside the call: this PC's mirrors are
 * kept out of that (their deaths arrive as the authority's KILLs), its own real ones are not. */
static int boss_defeat(uint8_t *a, int reward)
{
    uint8_t *st = AT(uint8_t *, a, A_STATS), *gm = gate_mng(), *hid[10];
    uint32_t c = AT(uint32_t, a, A_CHAR);
    int i;
    for (i = 0; i < s_bossDefeatedN; i++) if (s_bossDefeated[i] == a) return 0;
    if (s_bossDefeatedN < 8) s_bossDefeated[s_bossDefeatedN++] = a;
    if (!st || actor_gone(a)) return 0;
    AT(int32_t, st, S_HP) = 0;
    if (!reward && !(AT(uint32_t, a, A_FLAGS) & 0x10000)) { AT(uint32_t, st, S_KILL_XP) = 0; memset(st + S_DROP_ID, 0, 16); }
    memcpy(a + A_PREV, a + A_X, 8);
    memset(a + A_VEL, 0, 12);
    AT(int32_t, a, A_Z) = 0;              /* as the dispatcher clears +80 with +112/+120 */
    memset(hid, 0, sizeof hid);
    if ((c == 240 || c == 248) && gm)
        for (i = 0; i < 10; i++) {
            uint8_t *k = AT(uint8_t *, gm, GM_KILL + 8 * i);
            if (k && k != a && mir_by_actor(k)) { hid[i] = k; AT(uint8_t *, gm, GM_KILL + 8 * i) = NULL; }
        }
    ((ActorFn)RF4(MON_RVA_Boss_BeginDefeatSequence))(a);
    for (i = 0; gm && i < 10; i++)
        if (hid[i] && !AT(uint8_t *, gm, GM_KILL + 8 * i)) AT(uint8_t *, gm, GM_KILL + 8 * i) = hid[i];
    return (s_okDefeat && tick_of(a) != RF4(MON_RVA_Monster_TickBossDefeatExplosion)) ? 2 : 1;
}
static void mir_kill_boss(Mir *m, int killer)
{
    uint8_t *a = m->actor, *task = AT(uint8_t *, a, A_TASK), *v = AT(uint8_t *, a, A_BODY_VOL);
    int reward = !s_killerOnly || killer == me_player();
    int bound = m->bound;
    m->released = 1;
    if (!task || actor_gone(a)) return;
    /* its own post-tick (render, physics) and anim-end callback back; destroy stays wrapped */
    AT(void *, task, T_POST_TICK) = m->origPost ? m->origPost : RF4(MON_RVA_Actor_PostTickEnvironmental);
    AT(void *, a, A_CB_ANIM_END) = RF4(MON_RVA_Npc_FinalizeTeleportAndNotify);
    if (v && m->origSaved) { AT(uint8_t, v, HV_CHANNEL) = m->bodyCh; AT(uint8_t, v, HV_TESTMASK) = m->bodyMask; AT(void *, v, HV_CB_ATTACKER) = m->bodyCb; }
    if (!m->had40) AT(uint32_t, a, A_CONTROL) &= ~0x40u;
    boss_drop_rule_set(a, s_killerOnly && killer == me_player());
    if (boss_defeat(a, reward) == 2) {
        /* v4: the story path (239 / 236 in room 347): the boss was healed and this PC's story event is
         * queued; the boss is not destroyed and that event drives it. Own event boss: it becomes this
         * PC's real actor again (as on the authority). A plain mirror has no event here: removed. */
        if (m->bound) {
            int id = m->id;
            promote_restore(m, a);
            memset(m, 0, sizeof *m);
            mp_log("monsters: boss id %d (char %u): story defeat; this PC's own event takes the boss", id, AT(uint32_t, a, A_CHAR));
        } else {
            m->released = 0;
            mir_remove(m, "story defeat (no own event boss here)");
        }
        if (!bound) monsters_boss_drop_done(a);
        return;
    }
    mp_log("monsters: boss mirror id %d (char %u%s) defeated by player %d: this PC's defeat sequence runs", m->id, m->chr,
           m->bound ? ", own event boss" : "", killer == MON_NOBODY ? -1 : killer);
}

static void mir_kill(Mir *m, int killer)
{
    uint8_t *a = m->actor, *stats = AT(uint8_t *, a, A_STATS);
    int reward = !s_killerOnly || killer == me_player();
    if (m->released) return;
    if (killer == me_player() && !s_echo && (m->id < 10 || m->id >= MON_BOSS_ID0)) stats_on_defeat(m->boss);   /* stats.c: the authority credits my party */
    drop_carrier(a);
    if (m->boss && s_okBoss) { mir_kill_boss(m, killer); return; }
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
    /* an own copy can still sit in a slot (this PC's monspawn put it there during an earlier authority
     * term, or a promoted copy is bound again): take that slot. A second entry would leave a dangling
     * slot behind once mir_destroy clears only killSlot */
    for (i = 0; i < 10; i++)
        if (AT(uint8_t *, gm, GM_KILL + 8 * i) == m->actor) { m->inKill = 1; m->killSlot = i; return; }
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
    uint8_t *task, *a, *gm = gate_mng();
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
    lvs_mirror_level(a, s);   /* lvlscale: Actor_AdvanceLevelByDays to the sent level (the added part recorded) */
    memset(a + A_VEL, 0, 12);
    AT(int32_t, a, A_X) = s->x + dx;
    AT(int32_t, a, A_Y) = s->y;
    AT(int32_t, a, A_Z) = s->z;
    AT(uint16_t, a, A_FACING) = s->facing;
    /* never in echo mode (the real monsters there count against the same 10-slot cap) */
    m->boss = (uint8_t)is_boss_id(s->id);
    /* bosses too: the maze's victory portal and door barriers wait for the kill list to empty */
    if (!s_echo && (s->id < 10 || m->boss)) mir_enter_kill_list(m, s->id < 10 ? s->id : -1);
    if (s->flags & MSF_FRESH) ((ActorFn)RF4(MON_RVA_Monster_PlaySpawnEntryFxAndSfx))(a);
    mp_log("monsters: mirror id %d gen %u spawned (char %u, level %u%s)", s->id, s->gen, s->char_id, s->level,
           m->inKill ? ", in kill list" : "");
    return m;
}

/* mirror PC: this PC's own boss of the streamed char becomes the mirror, in place (its event keeps
 * waiting for this actor; its BGM and HP bar stay). Its AI script task is parked. */
static Mir *boss_bind(const MonState *s, uint32_t epoch)
{
    uint8_t *cand[8], *a = NULL, *task, *ctx;
    Mir *m;
    int n = s_echo ? 0 : boss_scan(cand, 8), i;   /* echo: the only own boss is the real, streamed one */
    for (i = 0; i < n && !a; i++)
        if (bf_bind_ok((uint16_t)AT(uint32_t, cand[i], A_CHAR), s->char_id) && hp_of(cand[i]) > 0 && trk_any_of(cand[i]) < 0) a = cand[i];
    if (!a || !(m = mir_free())) return NULL;
    task = AT(uint8_t *, a, A_TASK);
    memset(m, 0, sizeof *m);
    m->actor = a;
    m->id = s->id;
    m->gen = s->gen;
    m->chr = (uint16_t)AT(uint32_t, a, A_CHAR);   /* v10: an earlier form changes with the next state (mir_form_change) */
    m->epoch = epoch;
    m->born = s_tick;
    m->boss = 1;
    m->bound = 1;
    boss_unwrap(a);                              /* (only if this PC tracked it as an authority before) */
    mir_save_orig(m);
    ctx = AT(uint8_t *, a, A_AI_CTX);
    m->scriptTask = ctx ? child_task(task, NULL, ctx) : NULL;
    if (m->scriptTask) AT(void *, m->scriptTask, T_TICK) = (void *)mir_noop;
    install_hooks(m);
    lvs_bound_raise(a, s);   /* lvlscale: the levels the authority added */
    memset(a + A_VEL, 0, 20);
    mp_log("monsters: own boss char %u bound to the authority's boss id %d (demoted in place)", s->char_id, s->id);
    return m;
}

/* monspawn.c (MSF_EVENT): this PC's own copy of a scene-spawned monster of the streamed char (the same
 * map scene ran here), the nearest one not yet bound; NULL in echo mode or when there is none */
static uint8_t *event_candidate(const MonState *s)
{
    uint8_t *own[32], *best = NULL;
    int64_t bd = 0;
    int n = s_echo ? 0 : monspawn_own_event_monsters(own, 32), i;
    for (i = 0; i < n; i++) {
        uint8_t *a = own[i];
        int64_t dx, dy, d;
        if (!bf_bind_ok((uint16_t)AT(uint32_t, a, A_CHAR), s->char_id) || hp_of(a) <= 0 || trk_any_of(a) >= 0 || mir_by_actor(a) || actor_gone(a)) continue;
        dx = ((int64_t)AT(int32_t, a, A_X) - s->x) >> 12;
        dy = ((int64_t)AT(int32_t, a, A_Y) - s->y) >> 12;
        d = dx * dx + dy * dy;
        if (!best || d < bd) { best = a; bd = d; }
    }
    return best;
}
/* bind it in place as the mirror of id, as boss_bind does: its scene's later ops still find the actor
 * under its event key, a KILL runs this PC's own defeat on it, and removal makes it real again */
static Mir *event_bind(const MonState *s, uint32_t epoch, uint8_t *a)
{
    uint8_t *task = AT(uint8_t *, a, A_TASK), *ctx;
    Mir *m;
    if (!task || !(m = mir_free())) return NULL;
    memset(m, 0, sizeof *m);
    m->actor = a;
    m->id = s->id;
    m->gen = s->gen;
    m->chr = (uint16_t)AT(uint32_t, a, A_CHAR);   /* v10: an earlier form changes with the next state */
    m->epoch = epoch;
    m->born = s_tick;
    m->bound = 1;
    mir_save_orig(m);
    ctx = AT(uint8_t *, a, A_AI_CTX);
    m->scriptTask = ctx ? child_task(task, NULL, ctx) : NULL;
    if (m->scriptTask) AT(void *, m->scriptTask, T_TICK) = (void *)mir_noop;
    install_hooks(m);
    lvs_bound_raise(a, s);   /* lvlscale: the levels the authority added */
    memset(a + A_VEL, 0, 20);
    if (s->id < 10) mir_enter_kill_list(m, s->id);
    mp_log("monsters: own scene monster char %u bound to the authority's id %d (demoted in place%s)", s->char_id, s->id,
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
    if (!field_ok() || h->room != room_id() || h->place != place_now()) return;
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
    s_placeStream = 1;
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
        if (!m && is_boss_id(s->id)) {
            /* a boss: bind it to this PC's own boss of that char (event bosses), or, in the maze and in
             * echo mode, spawn a mirror; until then remember the newest state */
            BossPend *bp = &s_bossPend[s->id - MON_BOSS_ID0];
            if (!s_okBoss || (s->flags & MSF_DYING)) { bp->have = 0; continue; }
            if (!(m = boss_bind(s, epoch))) {
                if (!(maze_room(room_id()) || s_echo) || !(m = mir_spawn(s, dx, epoch))) {
                    if (!bp->have) bp->since = s_tick;
                    bp->have = 1; bp->epoch = epoch; bp->stamp = stamp; bp->s = *s;
                    continue;
                }
            }
            bp->have = 0;
        }
        if (!m) {
            if (s->flags & MSF_DYING) continue;
            if (s->flags & MSF_EVENT) {           /* monspawn.c: a scene's monster; this PC's own copy takes it */
                uint8_t *own = event_candidate(s);
                if (own && mp_local_scene(1)) continue;   /* after this PC's scene: its ops still drive the actor */
                if (own) m = event_bind(s, epoch, own);
            }
            if (!m && !(m = mir_spawn(s, dx, epoch))) continue;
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
        if (!is_gate_id(g[i].id)) continue;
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
    if (is_gate_id(e->id)) s_gateRec[e->id - MON_GATE_ID0].valid = 0;
    if (is_boss_id(e->id)) {
        s_bossPend[e->id - MON_BOSS_ID0].have = 0;
        /* a boss of this char that this PC's event spawns later (or spawned unbound) dies at once */
        if (e->kind == ME_KILL) s_bossDone = 1;
        if (e->kind == ME_KILL && s_bossKilledN < 8) s_bossKilled[s_bossKilledN++] = e->char_id;
        if (e->kind == ME_KILL && (e->flags & MEF_STORY)) s_bossStory = 1;   /* v10: the next phase comes from a one-PC scene */
    }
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
    /* v8: the status conditions my hit inflicted on the authority: Combat_ApplyDamageAndEffects' player
     * branch (+0xA24A7..+0xA2519), Combat_ApplyAttackEntry(me, 0x5B + 2 * bit) per condition */
    if (s_okProcXp && (r->flags & MRF_APPLIED) && (r->procs & 0x7F) && party(0) && field_ok()) {
        int i;
        __try {
            for (i = 0; i < 7; i++)
                if (r->procs & (1u << i)) ((AttackEntryFn)RF4(MON_RVA_Combat_ApplyAttackEntry))(party(0), (uint16_t)(0x5B + 2 * i));
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        mp_log("monsters: my hit on id %d inflicted conditions %02X: status-skill XP", r->id, r->procs);
    }
    if ((r->flags & MRF_APPLIED) && r->damage > 0 && !s_echo) stats_on_damage_dealt(r->damage);   /* stats.c: my hit on a remote monster */
    if (!(r->flags & MRF_APPLIED) || r->damage <= 0 || !field_ok()) return;
    m = mir_live(r->id);
    if (!m) {   /* killed meanwhile: the actor may still be fading */
        int i;
        for (i = 0; i < MAX_MIR; i++) if (s_mir[i].actor && s_mir[i].id == r->id && s_mir[i].gen == r->gen) { m = &s_mir[i]; break; }
    }
    if (!m || actor_gone(m->actor)) return;
    if (s_numFeed) return;   /* the authority's own numbers arrive as MK_NUMBER (all of them, every player) */
    ((DmgNumFn)RF4(MON_RVA_DamageNumber_Spawn))(m->actor, r->damage, AT(int32_t, m->actor, A_X), AT(int32_t, m->actor, A_Y), 0, 24, 0);
}

/* v4: species visuals of the authority's monsters */
static void on_vis(const uint8_t *msg, int len)
{
    const MonMsgHdr *h = (const MonMsgHdr *)msg;
    const MonVis *v = (const MonVis *)(msg + sizeof(MonMsgHdr));
    int i;
    if (len < (int)(sizeof(MonMsgHdr) + h->count * sizeof(MonVis))) return;
    for (i = 0; i < h->count; i++) {
        Mir *m = v[i].id < MON_IDS ? mir_live(v[i].id) : NULL;
        if (m && m->gen == v[i].gen) m->vis = v[i];
    }
}

/* the visual part of the species post-tick, on a mirror (its own post-tick is replaced by
 * mir_posttick: no physics, status damage, hit volumes or effects run). Called after mir_apply. */
static void vis_apply(Mir *m)
{
    uint8_t *a = m->actor, *model = AT(uint8_t *, a, A_MODEL), *node = AT(uint8_t *, a, A_NODE);
    int i;
    if (!model) return;
    if (m->vis.flags & MVF_SPIKE_VALID) {
        if (m->vis.flags & MVF_SPIKE) AT(uint32_t, a, A_CONTROL) |= 0x80000u;
        else AT(uint32_t, a, A_CONTROL) &= ~0x80000u;
    }
    if ((m->vis.flags & MVF_PHASE) && s_okVisFn[VISF_PHASE] && node && !(AT(uint32_t, node, N_FLAGS) & 2)
        && !(AT(uint32_t, a, A_FLAGS) & 0x200)) {
        /* Boss_TickProgressiveDamageOrDeathSequenceWithSfx: model +400 = phase, then the secondary
         * animation object (model +376) refreshes its time and re-evaluates into model +216 */
        uint8_t *obj = AT(uint8_t *, model, 376);
        if (obj && *(void ***)obj) {
            void **vt = *(void ***)obj;
            AT(float, model, 400) = (float)m->vis.phase;
            ((AnimRefreshFn)RF4(MON_RVA_N3DAnim_RefreshTime))(AT(void *, obj, 56));
            ((VCall1Fn)vt[1])(obj);
            ((VCall2Fn)vt[2])(obj, model + 216);
        }
        if (m->vis.phase > m->visPhase && m->vis.phase != 8)
            ((SfxFn)RF4(MON_RVA_Sfx_PlayAtWorldPos))(m->vis.phase == 9 ? 0x10022B0u : 0x10022B6u,
                                                     AT(int32_t, a, A_X), AT(int32_t, a, A_Y), 1.0f);
        m->visPhase = m->vis.phase;
    }
    if ((m->vis.flags & MVF_BONES) && s_okVisFn[VISF_BONES]) {
        const uint8_t *tab = (const uint8_t *)RF4(MON_RVA_BoneTable);
        for (i = 0; i < 14; i++) {
            uint32_t *w = (uint32_t *)(model + 0x51C + 4 * (tab[i] >> 5)), bit = 1u << (tab[i] & 31);
            if (m->vis.bones & (1u << i)) *w |= bit; else *w &= ~bit;
        }
    }
    if ((m->vis.flags & MVF_TINT) && s_okVisFn[VISF_TINT])
        for (i = 0; i < 12; i++) ((float *)model)[k_tintIdx[i]] = m->vis.tint[i] / 255.0f;
    /* from the stream itself, no MK_VIS needed */
    if (s_okVisFn[VISF_MOTION] && m->origPost == RF4(MON_RVA_PostTick_MotionFlag))
        AT(float, model, 396) = (AT(int32_t, a, A_X) != m->prevX || AT(int32_t, a, A_Y) != m->prevY) ? 1.0f : 0.0f;
    if (s_okVisFn[VISF_FLY] && m->origPost == RF4(MON_RVA_PostTick_FlyingCreature)) {
        uint32_t st = AT(uint32_t, a, A_ANIM_ORD);
        float tm = AT(float, model, M_TIME) + AT(float, model, M_RATE);   /* mir_apply pre-subtracted the rate */
        if ((st == 1 || st == 3) && m->prevTime < 60.0f && tm >= 60.0f)
            ((SfxFn)RF4(MON_RVA_Sfx_PlayAtWorldPos))(0x10022B1u, AT(int32_t, a, A_X), AT(int32_t, a, A_Y), 1.0f);
        m->prevTime = tm;
    }
    m->prevX = AT(int32_t, a, A_X);
    m->prevY = AT(int32_t, a, A_Y);
}

/* v8, victim side: the action Combat_ResolveHit starts on its victim for a bind / drain projectile
 * (+0xA3850..+0xA38A0, after the damage, on the defender's task): char 127 -> Action_TriggerActor(93) twice
 * (ActionConstructor_Action93_Archive2107 +0xC0A10: holds the victim's velocity at 0, button presses
 * shorten it), 270 -> Action_TriggerActor(153) (+0xC0DE0), 271 -> Action_TriggerAttacker(154, payload +32 =
 * the caster) (+0xC0F50): ActionTask_TickHpDrainBindAndStruggleEscape (+0xC10C0) drains the victim every
 * 32 frames (128 for a boss) and heals the caster, stick movement shortens it. The caster here is the
 * mirror: its heal is local (the stream overwrites its HP); the drain tick drops it once its task dies. */
static void effect_grab(uint8_t *tgt, uint8_t *caster, uint16_t pc)
{
    void *task = AT(void *, tgt, A_TASK);
    if (!task) return;
    __try {
        if (pc == 127) {
            ((TriggerActorFn)RF4(MON_RVA_Action_TriggerActor))(task, 0x5D, 0, 0);
            ((TriggerActorFn)RF4(MON_RVA_Action_TriggerActor))(task, 0x5D, 0, 0);
        } else if (pc == 270) {
            ((TriggerActorFn)RF4(MON_RVA_Action_TriggerActor))(task, 0x99, 0, 0);
        } else if (pc == 271) {
            int64_t payload[14];
            memset(payload, 0, sizeof payload);
            payload[4] = (int64_t)caster;
            ((TriggerFn)RF4(MON_RVA_Action_TriggerAttacker))(task, 0x9A, payload);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

/* v8, victim side: a forwarded grab (MHF_GRAB), done to my real player (or companion) the way
 * Actor_TickGrabSlamAndThrow (+0x161E10) does it to its +264 victim. That tick keeps the grab only while
 * the victim is knocked down / airborne (Actor_IsInBusyOrStunnedState +0xA6CE0); every frame it holds the
 * victim (+0x32 = 4: the hit-stun word, the victim's pose stays frozen; control |= 0x20 untouchable, | 4
 * in the slam); every 32 slam frames it hits (rand(stats+16 + stats+28) + 1 through Combat_ComputeDamage
 * +0x95A70, Actor_DecrementHP +0xB1C60, DamageNumber_SpawnWithStyle +0xB5790, sound 0x1002221, spark and
 * flash on the grabber); after 180 frames it throws (+0x32 = 1, control & ~0x24, velocity +-40960 by the
 * grabber's +0x88 sign, +120 = -2048, height -8192, Actor_BeginFaintOrDeathSequence +0xA71E0, +180 =
 * Combat_GetStatusProcMask +0x961B0 of the throw's procs, sound 0x10022BC). The grabber here is the
 * mirror (sparks at it); its own pull and slam animation are not shown (the authority ended its grab at
 * once: grab_scan). A victim that stops being knocked down, a mirror that goes away, or leaving the field
 * releases it early (control & ~0x24, +0x32 = 1). */
#define GRAB_SLAM_FRAMES 180
static struct {
    int on;
    uint8_t id, gen, aux;
    uint8_t *victim;
    uint16_t victimChar;
    uint32_t frame;
    uint32_t range;
    uint16_t proc[7];
} s_hold;

static void grab_hold_end(int thrown)
{
    uint8_t *v = s_hold.victim;
    s_hold.on = 0;
    if (!v || thrown) return;
    /* only a victim that is still one of this player's party actors (a companion that left the party,
     * or a party rebuilt by a room change, may be freed: writing to it would corrupt the heap) */
    if ((v != party(0) && v != party(1) && v != party(2)) || task_dying(v)
        || (uint16_t)AT(uint32_t, v, A_CHAR) != s_hold.victimChar) return;
    __try {
        AT(uint16_t, v, A_HITSTOP + 2) = 1;
        AT(uint32_t, v, A_CONTROL) &= ~0x24u;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    mp_log("monsters: grab of id %d released early", s_hold.id);
}

static void grab_hold_tick(void)
{
    uint8_t *v = s_hold.victim, *a;
    Mir *m;
    if (!s_hold.on) return;
    m = mir_live(s_hold.id);
    if (!v || !field_ok() || (v != party(0) && v != party(1) && v != party(2)) || task_dying(v)
        || (uint16_t)AT(uint32_t, v, A_CHAR) != s_hold.victimChar
        || !m || m->gen != s_hold.gen || !(a = m->actor) || actor_gone(a)) { grab_hold_end(0); return; }   /* (ends without touching a victim that went) */
    if (actor_paused(v)) return;
    if (!((BoolActorFn)RF4(MON_RVA_Actor_IsInBusyOrStunnedState))(v)) { grab_hold_end(0); return; }
    __try {
        AT(uint16_t, v, A_HITSTOP + 2) = 4;
        AT(uint32_t, v, A_CONTROL) |= 0x24u;
        if ((s_hold.frame & 0x1F) == 0) {
            uint8_t ai[0x168];
            uint64_t r;
            int32_t x, y;
            int dmg;
            /* the slam's spark + flash: rand jitter on the grabber's position, as the tick */
            r = RF4V(uint64_t, MON_RVA_g_mmixRandomState) * 0x5D588B656C078965ull + 2531011;
            x = AT(int32_t, a, A_X) - (int32_t)(((r >> 32) & 0x1F) << 12) + 0x10000;
            r = r * 0x5D588B656C078965ull + 2531011;
            RF4V(uint64_t, MON_RVA_g_mmixRandomState) = r;
            y = AT(int32_t, a, A_Y) + (int32_t)(((r >> 32) & 0xF) << 12);
            if (AT(void *, a, A_TASK)) {
                ((TriggerActorFn)RF4(MON_RVA_Action_TriggerActor))(AT(void *, a, A_TASK), 2, x, y);
                ((TriggerActorFn)RF4(MON_RVA_Action_TriggerActor))(AT(void *, a, A_TASK), 3, x, y);
            }
            ((SfxIdFn)RF4(MON_RVA_Sfx_PlayById))(0x1002221u, ((VoiceFn)RF4(MON_RVA_Sfx_FindOrPreemptVoice))());
            memset(ai, 0, sizeof ai);
            r = RF4V(uint64_t, MON_RVA_g_mmixRandomState) * 0x5D588B656C078965ull + 2531011;
            RF4V(uint64_t, MON_RVA_g_mmixRandomState) = r;
            AT(int32_t, ai, 324) = (int32_t)(((r >> 32) * (uint64_t)s_hold.range) >> 32) + 1;
            dmg = ((ComputeDmgFn)RF4(MON_RVA_Combat_ComputeDamage))(v, ai, 0, 0) >> 12;
            ((DecHpFn)RF4(MON_RVA_Actor_DecrementHP))(v, dmg);
            ((DmgNumStyleFn)RF4(MON_RVA_DamageNumber_SpawnWithStyle))(v, dmg, AT(int32_t, v, A_X), AT(int32_t, v, A_Y), 0);
        }
        if (++s_hold.frame > GRAB_SLAM_FRAMES) {
            uint8_t ai[0x168];
            int i;
            AT(uint16_t, v, A_HITSTOP + 2) = 1;
            AT(uint32_t, v, A_CONTROL) &= ~0x24u;
            AT(int32_t, v, A_VEL) = (s_hold.aux & MHA_THROW_NEG) ? -40960 : 40960;
            AT(int32_t, v, A_VEL + 4) = 0;
            AT(int32_t, v, A_VEL + 8) = -2048;
            AT(int32_t, v, A_Z) = -8192;
            ((FaintFn)RF4(MON_RVA_Actor_BeginFaintOrDeathSequence))(v, 0);
            memset(ai, 0, sizeof ai);
            for (i = 0; i < 7; i++) AT(uint16_t, ai, AI_PROC + 2 * i) = s_hold.proc[i];
            AT(uint32_t, v, A_AILMENTS) = (uint16_t)((ProcMaskFn)RF4(MON_RVA_Combat_GetStatusProcMask))(v, ai);
            ((SfxIdFn)RF4(MON_RVA_Sfx_PlayById))(0x10022BCu, ((VoiceFn)RF4(MON_RVA_Sfx_FindOrPreemptVoice))());
            mp_log("monsters: grab of id %d: thrown", s_hold.id);
            grab_hold_end(1);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { grab_hold_end(0); }
}

/* a forwarded grab: hold the victim when it is knocked down (the grab tick's own condition). The hit
 * that knocked it down arrives first (same queue); 0 = wait a few ticks for it, -1 = fall back. */
static int grab_hold_begin(const InHit *e, uint8_t *tgt)
{
    const MonHit *h = &e->h;
    int i;
    if (!s_okHold || !h->crit_q12) return -1;
    if (s_hold.on) return s_hold.victim == tgt ? 1 : -1;   /* already held: the game ignores a second grab */
    if (!((BoolActorFn)RF4(MON_RVA_Actor_IsInBusyOrStunnedState))(tgt)) return (s_tick - e->t < 20) ? 0 : -1;
    memset(&s_hold, 0, sizeof s_hold);
    s_hold.on = 1;
    s_hold.id = h->id;
    s_hold.gen = h->gen;
    s_hold.aux = h->aux;
    s_hold.victim = tgt;
    s_hold.victimChar = (uint16_t)AT(uint32_t, tgt, A_CHAR);
    s_hold.range = h->crit_q12;
    for (i = 0; i < 7; i++) s_hold.proc[i] = h->proc[i];
    mp_log("monsters: id %d grabbed %s: held (slam range %u)", h->id, h->target ? "my companion" : "me", s_hold.range);
    return 1;
}

/* puppet.c: on the victim's PC, expose an active forwarded grab as a monster carrier. The victim's
 * PuppetState then lets every observer attach its puppet to the matching boss mirror's right hand. */
int monsters_grab_carrier_key(const void *victim, uint8_t *id, uint8_t *gen)
{
    Mir *m;
    if (!s_okHold || !s_hold.on || !victim || s_hold.victim != victim || !id || !gen || s_hold.id >= MON_IDS) return 0;
    m = mir_live(s_hold.id);
    if (!m || m->gen != s_hold.gen || m->released || m->parked) return 0;
    *id = s_hold.id; *gen = s_hold.gen;
    return 1;
}

/* victim side: mirror h->id's attack lands on my slot 0 through Combat_ResolveHit. 1 = finished. */
/* v7: h->target 1 / 2 = the authority's monster hit this player's companion g_playerActor[1] / [2]
 * through its companion puppet there: the same call on that companion's body (its own defence, faint
 * and knockback are the game's). Dropped when that slot now holds another char or nothing. */
static int apply_monster_attack(const InHit *e)
{
    const MonHit *h = &e->h;
    uint8_t *me = party(0), *tgt, *mystats, *body, *a, *astats;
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
    tgt = me;
    if (h->target) {
        tgt = h->target <= 2 ? party(h->target) : NULL;
        if (!tgt || tgt == me || task_dying(tgt) || (uint16_t)AT(uint32_t, tgt, A_CHAR) != h->target_char) {
            mp_log("monsters: id %d hit my companion %d (char %u), which is not here any more: dropped", h->id, h->target, h->target_char);
            return 1;
        }
        if (actor_paused(tgt)) return 0;
    }
    mystats = AT(uint8_t *, tgt, A_STATS);
    body = AT(uint8_t *, tgt, A_BODY_VOL);
    if (!mystats || !body) return 1;
    dx = (AT(int32_t, a, A_X) - AT(int32_t, tgt, A_X)) >> 12;
    dy = (AT(int32_t, a, A_Y) - AT(int32_t, tgt, A_Y)) >> 12;
    if (dx < -400 || dx > 400 || dy < -400 || dy > 400) return 1;
    if (h->flags & MHF_GRAB) {   /* v8: the grab tick's hold when the victim is down, else the old one-hit form */
        int g = grab_hold_begin(e, tgt);
        if (g >= 0) return g;
    }

    volume_from_hit(h, a);
    astats = AT(uint8_t *, a, A_STATS);
    memcpy(snapA, a, sizeof snapA);
    if (astats) memcpy(snapS, astats, sizeof snapS);
    myLast = AT(void *, tgt, A_LAST_ATTACKER);
    AT(uint32_t, a, A_CONTROL) &= ~0x40000020u;
    if (h->flags & MHF_OWNER_BOOST) AT(uint32_t, a, A_MISC) |= 0x10000; else AT(uint32_t, a, A_MISC) &= ~0x10000u;
    AT(int32_t, a, A_Z) = 0;
    hp0 = AT(int32_t, mystats, S_HP);
    rc = ((ResolveFn)RF4(MON_RVA_Combat_ResolveHit))(s_atk, body);
    hp1 = AT(int32_t, mystats, S_HP);
    memcpy(a, snapA, sizeof snapA);
    if (astats) memcpy(astats, snapS, sizeof snapS);
    /* v8: a bind / drain projectile: Combat_ResolveHit reached its damage part (it wrote the victim's +288
     * just before) and the victim is no projectile, so the game would start the action now */
    if (s_okEffGrab && h->proj_char && !rc && AT(uint8_t *, tgt, A_LAST_ATTACKER) == a && !(AT(uint32_t, tgt, A_FLAGS) & 0x100)) {
        effect_grab(tgt, a, h->proj_char);
        mp_log("monsters: id %d's projectile (char %u) %s %s", h->id, h->proj_char, h->proj_char == 127 ? "binds" : "drains",
               h->target ? "my companion" : "me");
    }
    AT(void *, tgt, A_LAST_ATTACKER) = myLast;          /* no pointer to a mirror left in the victim */
    /* v4: a carry grab (attack flag 0x8000 of Marionetta, char 231: Combat_ResolveHit ran
     * Actor_OnGrabbedByMount, so my player now follows the mirror while the mirror's action state
     * +460 is 17/18). The stream shows that state 6 ticks late: hold it at 17 until it arrives. */
    if (s_okGrab && (h->atk_flags & 0x8000) && tick_of(tgt) == RF4(MON_RVA_Actor_TickWhileCarriedByMount)
        && AT(uint8_t *, tgt, A_CARRIER) == a) {
        uint32_t st = AT(uint32_t, a, A_ANIM_ORD);
        m->carryHold = 1;
        m->carryUntil = s_tick + 90;
        if (st != 17 && st != 18) AT(uint32_t, a, A_ANIM_ORD) = 17;
        mp_log("monsters: id %d carries %s (grab)", h->id, h->target ? "my companion" : "me");
    }
    mp_log("monsters: id %d %s %s: %s, HP %d -> %d (base %d, flags %X)", h->id, (h->flags & MHF_GRAB) ? "grabbed" : "hit",
           h->target ? "my companion" : "me", rc ? "rejected by Combat_ResolveHit" : "applied", hp0, hp1, h->base_atk, h->atk_flags);
    return 1;
}

static int  mirror_for_tame(uint8_t *mon, Mir **out);
static void send_tame(Mir *m, uint8_t kind, uint16_t item, uint8_t ilevel);
static void send_item(Mir *m, const uint8_t *item, uint8_t flags);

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
    /* the player's interaction volume: the game records the nearest candidate as the give/brush
     * target (ActorInner +1280). Without it a mirror is never offered GIVE, so taming a mirror could
     * not start; the roll and pet calls themselves are hooked (tame_roll_hook / tame_pet_hook). */
    if (s_okTame && AT(void *, a, HV_CB_ATTACKER) == RF4(MON_RVA_Player_HitCb_TrackInteract)) return 0;
    if (m->untouchable) return 2;
    if (AT(void *, a, HV_CB_ATTACKER) != RF4(MON_RVA_Combat_ResolveHit)) return 2;
    /* v4: an item this player threw (item actor, flag 0x10, thrower at +264): Combat_IsImmuneToHit's
     * monster branch would use it on the monster (Item_UseOnActor) and roll the tame. On a mirror both
     * go to the authority (v5: MK_ITEM with the item record, applied to the real monster there; before
     * v5 only the roll, as MK_TAME); nothing is applied here (the stream brings HP and conditions back).
     * The item is spent here as that branch spends it, and the pair counts as a hit, so the item ends
     * its flight as it does on a real monster. */
    if (src && (AT(uint32_t, src, A_FLAGS) & 0x10) && !(AT(uint32_t, src, A_FLAGS) & 0x100)) {
        uint16_t *rec = (uint16_t *)(src + A_ITEM_REC);
        uint8_t *ictx = AT(uint8_t *, src, A_AI_CTX);
        Mir *tm;
        if (!s_okThrow || AT(uint8_t *, src, A_HELD) != me) return 2;      /* someone else's item: not here */
        if (!((uint16_t)((rec[0] & 0x7FF) - 1102) & 0xFFFA)) return 2;   /* 1102/1103/1106/1107: the prank path, not food */
        /* the branch's early outs this PC can see: an asleep monster (+0xB4 bit 0x08, streamed) takes
         * the item untouched, and an item whose work (+296) +63 is 3 is not used (both: nothing spent) */
        if (s_okItem && ((AT(uint32_t, m->actor, A_AILMENTS) & 8) || (ictx && AT(uint8_t, ictx, 63) == 3))) return 1;
        ((SfxFn)RF4(MON_RVA_Sfx_PlayAtWorldPos))(0x100224Bu, AT(int32_t, m->actor, A_X), AT(int32_t, m->actor, A_Y), 1.0f);
        if (s_okItem) send_item(m, src, 0);
        else if (mirror_for_tame(m->actor, &tm)) send_tame(tm, MT_ITEM, (uint16_t)(rec[0] & 0x7FF), *((uint8_t *)rec + 4));
        else mp_log("monsters: item %u thrown at mirror id %d (not tameable here)", rec[0] & 0x7FF, m->id);
        if (rec[0] >= 0x800) ((DecChargesFn)RF4(MON_RVA_InventorySlot_DecCharges))(rec, 1);
        return 1;
    }
    owner = resolve_owner(src, &proj);
    comp = owner && (owner == party(1) || owner == party(2));
    if (!owner || (owner != me && !comp)) return 2;   /* thrown items, NPCs, other monsters, mirrors */
    if (AT(int32_t, a, AI_BASE) == 0) return 2;
    hit_from_volume(h, a, owner, proj);
    h->id = (uint8_t)m->id;
    h->gen = m->gen;
    if (comp) { h->flags |= MHF_COMPANION; h->target = (uint8_t)(owner == party(1) ? 1 : 2); }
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
/* v10: the authority's actor changed form (same id and generation, another char: ScriptedAction11
 * +0x8F3F0 Ambrosia 228 -> 229, ScriptedAction02 +0x8CB40 / 00 +0x8C180 Raccoon 189 -> Magnuto 220 / 221;
 * bossform.h). A mirror's AI never runs, so the mirror does what the action does to its actor, the game's
 * way: char, template and recomputed stats (Char_GetTemplate +0x1C63B0, Actor_RecomputeAllStats +0xAD440:
 * scale, body radius, model +0x220 and anim base +0x222 ids, drops), the stats the action keeps, and the
 * model swap (Actor_SpawnCharacterChangeTransformTask +0xA6900 when actor +0x10 bit 8 and a scene node,
 * as the actions test). HP, max HP, level, scale and the clip come from the stream as before; the clip is
 * applied again to the new model (mir_apply, modelSeen). The barrage and screen effect of the cinematic
 * are not replayed (their actions' constructors were not checked); its sound is. */
static void mir_form_change(Mir *m, const MonState *s)
{
    uint8_t *a = m->actor, *st = AT(uint8_t *, a, A_STATS), *tpl;
    uint16_t from = (uint16_t)AT(uint32_t, a, A_CHAR), to = s->char_id;
    int r = bf_recipe(from, to), model = 0;
    m->chr = to;
    if (r == BF_NONE || !st) return;
    __try {
        if (r == BF_REFORM) {
            /* ScriptedAction11 state 0 (+0x8F4DA..+0x8F5BB): keep max HP, +444, +218 (tame base); level
             * the new form up to the old level by days */
            uint16_t lvl = AT(uint16_t, st, S_LEVEL), tame = AT(uint16_t, st, 0xDA);
            uint32_t lx = AT(uint32_t, st, S_KILL_XP);
            int32_t hpMax = AT(int32_t, st, S_HP_MAX);
            AT(uint32_t, a, A_CHAR) = to;
            tpl = ((TemplateFn)RF4(MON_RVA_Char_GetTemplate))(to);
            ((RecomputeFn)RF4(MON_RVA_Actor_RecomputeAllStats))(a, tpl);
            st = AT(uint8_t *, a, A_STATS);
            if (AT(uint16_t, st, S_LEVEL) < lvl)
                ((LevelFn)RF4(MON_RVA_Actor_AdvanceLevelByDays))(a, (uint32_t)(lvl - AT(uint16_t, st, S_LEVEL)));
            AT(int32_t, st, S_HP_MAX) = hpMax;
            AT(uint32_t, st, S_KILL_XP) = lx;
            AT(uint16_t, st, 0xDA) = tame;
        } else {
            /* ScriptedAction02 (+0x8CC7D..+0x8CE10; 00 keeps the same block): stats +0x1A0..+0x203 (level, +444,
             * ...), +0, +8, +0x10..+0x1B kept, attack / defence / magic / magic defence (+0x1C/+0x20/+0x24/+0x28)
             * keep their bonus over the old template (template +0x2C/+0x30 attributes, +0x34 vit, +0x3C/+0x40/+0x48/
             * +0x4C flat values) */
            uint8_t blk[0x64];
            int32_t k0 = AT(int32_t, st, 0), k8 = AT(int32_t, st, 8), k10 = AT(int32_t, st, 0x10),
                    k14 = AT(int32_t, st, 0x14), k18 = AT(int32_t, st, 0x18), vit, dAtk, dDef, dMat, dMdf;
            uint8_t *old = ((TemplateFn)RF4(MON_RVA_Char_GetTemplate))(from);
            memcpy(blk, st + 0x1A0, sizeof blk);
            vit = AT(int32_t, old, 0x34) >> 1;
            dAtk = AT(int32_t, st, 0x1C) - AT(int32_t, old, 0x3C) - AT(int32_t, old, 0x2C);
            dMat = AT(int32_t, st, 0x24) - AT(int32_t, old, 0x40) - AT(int32_t, old, 0x30);
            dDef = AT(int32_t, st, 0x20) - AT(int32_t, old, 0x48) - vit;
            dMdf = AT(int32_t, st, 0x28) - AT(int32_t, old, 0x4C) - vit;
            AT(uint32_t, a, A_CHAR) = to;
            tpl = ((TemplateFn)RF4(MON_RVA_Char_GetTemplate))(to);
            ((RecomputeFn)RF4(MON_RVA_Actor_RecomputeAllStats))(a, tpl);
            st = AT(uint8_t *, a, A_STATS);
            memcpy(st + 0x1A0, blk, sizeof blk);
            AT(int32_t, st, 0) = k0; AT(int32_t, st, 8) = k8; AT(int32_t, st, 0x10) = k10;
            AT(int32_t, st, 0x14) = k14; AT(int32_t, st, 0x18) = k18;
            AT(int32_t, st, 0x1C) += dAtk; AT(int32_t, st, 0x24) += dMat;
            AT(int32_t, st, 0x20) += dDef; AT(int32_t, st, 0x28) += dMdf;
        }
        if ((AT(uint32_t, a, A_FLAGS) & 8) && AT(void *, a, A_NODE)) {
            ((CharChangeFn)RF4(MON_RVA_Actor_SpawnCharChangeTask))(a, 0);
            model = 1;
        }
        ((SfxFn)RF4(MON_RVA_Sfx_PlayAtWorldPos))(SE_TRANSFORM, AT(int32_t, a, A_X), AT(int32_t, a, A_Y), 1.0f);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        mp_log("monsters: mirror id %d: the form change %u -> %u faulted", m->id, from, to);
    }
    m->formChanged = 1;
    mp_log("monsters: mirror id %d (%s) changed form with the authority's: char %u -> %u%s", m->id,
           m->bound ? "own boss" : "mirror", from, to, model ? "" : " (no model swap: actor +0x10 bit 8 or its node missing)");
}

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
        if (t >= 0.5f) { c.anim = Bn->s.anim; c.anim_ord = Bn->s.anim_ord; c.flags = Bn->s.flags; c.hp = Bn->s.hp; c.rate_q8 = Bn->s.rate_q8; c.ailments = Bn->s.ailments; }
        if (A->s.anim == Bn->s.anim && Bn->s.anim_time >= A->s.anim_time)
            animTime = A->s.anim_time + (Bn->s.anim_time - A->s.anim_time) * t;
        else if (t >= 0.5f) animTime = Bn->s.anim_time;
    }
    /* the previous position, as the game's movement leaves it: a damage number over an actor moves by
     * x/y - this each frame (its task's tick +0xC5B20); stale, numbers over a mirror flew off at once */
    if (s_okForm && c.char_id && c.char_id != m->chr) mir_form_change(m, &c);
    memcpy(a + A_PREV, a + A_X, 8);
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
    /* v5: the authority's status conditions; mir_posttick draws their icon (status_icon). Faint (0x40)
     * is left out: the game turns it into HP 0 at once. Nothing local reads these bits for damage: the
     * post-tick that would tick poison / cold / sleep is replaced on a mirror. */
    if (s_okIcon) AT(uint32_t, a, A_AILMENTS) = (AT(uint32_t, a, A_AILMENTS) & ~0x7Fu) | (c.ailments & 0x3Fu);
    /* animation, as puppet.c: load the new clip before releasing the old, pre-subtract the rate */
    model = AT(uint8_t *, a, A_MODEL);
    if (!model) return;
    /* the streamed id indexes the file table unchecked in nsFileArchive_Load: only a real clip (.bfskl) file */
    /* v10: a new model (form change, CharChangeTask) has no clip yet: apply the streamed one again */
    if (c.anim && c.anim < 0x8000 && (c.anim != (uint16_t)AT(uint32_t, a, A_ANIM_ID) || model != m->modelSeen)
        && charmodel_is_clip_file(c.anim)) {
        uint32_t cur = AT(uint32_t, a, A_ANIM_ID);
        void *arc = ((LoadFn)RF4(MON_RVA_nsFileArchive_Load))(c.anim, 0x40, 0, 0);
        if (arc) {
            AT(uint32_t, a, A_ANIM_ID) = c.anim;
            ((ApplyAnimFn)RF4(MON_RVA_Actor_ApplyAnimArchiveToWidget))(model, arc);
            if (cur) ((ReleaseFn)RF4(MON_RVA_nsFileArchive_Release))((int)cur, 0);
            keep_clip(m, c.anim);
            m->modelSeen = model;
        }
    }
    if (m->carryHold) {                                 /* v4: a carry grab on my player (apply_monster_attack) */
        if (c.anim_ord == 17 || c.anim_ord == 18 || (int32_t)(s_tick - m->carryUntil) >= 0) m->carryHold = 0;
        else c.anim_ord = 17;
    }
    AT(uint32_t, a, A_ANIM_ORD) = c.anim_ord;
    if (c.flags & MSF_LOOP) AT(uint32_t, model, N_FLAGS) |= M_FLAG_LOOP;
    else AT(uint32_t, model, N_FLAGS) &= ~M_FLAG_LOOP;
    rate = c.rate_q8 / 256.0f;
    if (rate == 0.0f) rate = 1.0f / 1024;
    AT(float, model, M_RATE) = rate;
    AT(float, model, M_TIME) = ng_clip_time(animTime) - rate;   /* secgame: never a received NaN */
}

/* mirror PC, bosses (v3): bind streamed bosses to own bosses that spawned late, defeat own bosses
 * whose char the authority already killed here, and remove this PC's own kill-list monsters while a
 * boss is mirrored (its summons and the event's adds exist on the authority and are streamed) */
static void boss_mirror_tick(void)
{
    uint8_t *cand[8], *gm = gate_mng();
    int i, j, n, fight = 0;
    for (i = 0; i < MON_IDS - MON_BOSS_ID0; i++) {
        BossPend *bp = &s_bossPend[i];
        Mir *m;
        RingEnt *r;
        if (!bp->have || bp->epoch != s_mirEpoch || (int32_t)(s_newest - bp->stamp) > MIRROR_STALE) { bp->have = 0; continue; }
        if (mir_live(bp->s.id)) { bp->have = 0; continue; }
        if (!(m = boss_bind(&bp->s, bp->epoch))) {
            /* this PC's event did not spawn it (refused while another player's event runs, other story
             * state): show a plain mirror, rebound below if the own boss appears later */
            if (s_tick - bp->since < bf_bind_wait(s_bossStory, BOSS_BIND_WAIT) || !(m = mir_spawn(&bp->s, 0, bp->epoch))) continue;
            mp_log("monsters: no own boss of char %u: showing a mirror of the authority's", bp->s.char_id);
        }
        r = &m->ring[m->ringPos++ % RING];
        r->stamp = bp->stamp;
        r->have = 1;
        r->s = bp->s;
        m->lastStamp = bp->stamp;
        bp->have = 0;
    }
    n = boss_scan(cand, 8);
    /* an own boss appeared after a plain mirror was shown: it takes the mirror's place */
    for (i = 0; i < MAX_MIR && !maze_room(room_id()); i++) {
        Mir *m = &s_mir[i];
        const MonState *ns;
        uint32_t ep;
        if (!m->actor || !m->boss || m->bound || m->released || m->parked || !(ns = mir_newest(m))) continue;
        for (j = 0; j < n; j++) if (bf_bind_ok((uint16_t)AT(uint32_t, cand[j], A_CHAR), m->chr) && hp_of(cand[j]) > 0) break;
        if (j == n) continue;
        {
            MonState st = *ns;
            Mir *b;
            ep = m->epoch;
            mir_remove(m, "own boss appeared");
            if ((b = boss_bind(&st, ep)) != NULL) {
                RingEnt *r = &b->ring[b->ringPos++ % RING];
                r->stamp = s_newest; r->have = 1; r->s = st; b->lastStamp = s_newest;
            }
        }
    }
    n = boss_scan(cand, 8);                      /* (bound ones are mirrors now, not candidates) */
    for (i = 0; i < n; i++)
        for (j = 0; j < s_bossKilledN; j++)
            if (bf_same_line((uint16_t)AT(uint32_t, cand[i], A_CHAR), s_bossKilled[j]) && hp_of(cand[i]) > 0) {
                mp_log("monsters: own boss char %u: the authority already defeated it here; defeat sequence", s_bossKilled[j]);
                boss_drop_rule_set(cand[i], 0);
                boss_defeat(cand[i], !s_killerOnly);
                break;
            }
    for (i = 0; i < MAX_MIR; i++) fight |= s_mir[i].actor && s_mir[i].boss && !s_mir[i].released;
    if (!fight || s_echo || !gm) return;
    for (i = 0; i < 10; i++) {
        uint8_t *a = AT(uint8_t *, gm, GM_KILL + 8 * i);
        if (a && !mir_by_actor(a) && share_filter(a) && !actor_gone(a)) {
            mp_log("monsters: own kill-list monster char %u removed (the authority's boss fight is mirrored)", AT(uint32_t, a, A_CHAR));
            ((ActorFn)RF4(MON_RVA_Task_MarkForDestruction))(a);
        }
    }
}

/* A bound scene copy (event_bind / demote_all) while a scene of this PC's own that may address it runs
 * (monspawn_scene_drives: a map- or global-bank scene, the copy still registered under its event key).
 * The scene's ops drive an event actor the game's way: a walk (ops 160/161) is a move task
 * (EventActor_TickMoveOrComplete +0x1D3CF0) that writes the actor's velocity +0x70 each frame
 * (Monster_TryStepWithCollision +0x23A900) for the actor's physics post-tick to apply, a turn (op 163)
 * sets the target facing +0x9E, an animation (op 167) starts a clip on the model. WaitEventActorMoveDone
 * (op 164, +0x214BC0) waits until record +10 bit 0x4 (move task) is clear and, with bit 0x8, until
 * +0x9C == +0x9E; WaitEventActorAnimDone (op 169) until the node's clip-finished bit. Mirroring every
 * frame (stream position, clip and clip time; velocity zeroed; mir_posttick instead of the physics)
 * kept those waits from ever ending: the scene stalled. While such a scene runs the stream is not
 * applied (the inert hooks stay: no state tick, no AI); the velocity is applied as the replaced post-tick
 * would (without its collision), a pending turn is completed at once, and the clip plays out through
 * mir_posttick's sync. When the scene ends the stream takes the copy back. 1 = driven by the scene. */
static int scene_drive(Mir *m)
{
    uint8_t *a = m->actor;
    int turn = 0;
    if (!monspawn_scene_drives(a, &turn)) {
        if (m->sceneDrive) { m->sceneDrive = 0; mp_log("monsters: mirror id %d (own scene copy): the scene ended; streamed again", m->id); }
        return 0;
    }
    if (!m->sceneDrive) {
        m->sceneDrive = 1;
        mp_log("monsters: mirror id %d (own scene copy, char %u): a scene here drives it until it ends", m->id, m->chr);
    }
    memcpy(a + A_PREV, a + A_X, 8);
    AT(int32_t, a, A_X) += AT(int32_t, a, A_VEL);
    AT(int32_t, a, A_Y) += AT(int32_t, a, A_VEL + 4);
    memset(a + A_VEL, 0, 8);                            /* the move task writes it again each frame */
    memset(a + A_DRIFT, 0, 8);
    if (turn) AT(uint16_t, a, A_FACING) = AT(uint16_t, a, A_FACING + 2);
    return 1;
}

static void mirrors_tick(void)
{
    double target;
    int i;
    /* playback clock in authority ticks */
    if (s_ad.d <= 0) ad_reset(&s_ad, INTERP_DELAY);
    target = (double)s_newest - s_ad.d;
    if (!s_playValid) { s_play = target; s_playValid = 1; }
    else {
        double err;
        s_play += 1.0;
        err = target - s_play;
        if (err > 60.0 || err < -60.0) s_play = target;
        else s_play += err * 0.05;
        ad_note(&s_ad, (double)s_newest - s_play, DELAY_LO, DELAY_HI);
        if (s_play > (double)s_newest) s_play = (double)s_newest;
    }
    if (s_okBoss && s_role == ROLE_MIRROR) boss_mirror_tick();
    for (i = 0; i < MAX_MIR; i++) {
        Mir *m = &s_mir[i];
        if (!m->actor || m->released) continue;
        if (actor_gone(m->actor)) { m->released = 1; drop_carrier(m->actor); continue; }     /* the game removed it */
        install_hooks(m);                               /* reassert: alerts/actions may switch the state tick */
        if (m->parked) { memset(m->actor + A_VEL, 0, 20); continue; }
        if (m->bound && !m->boss && scene_drive(m)) continue;
        if (s_tick - s_lastRx < 30 && (m->lastStamp ? (int32_t)(s_newest - m->lastStamp) > MIRROR_STALE
                                                    : s_tick - m->born > 2 * MIRROR_STALE)) { mir_remove(m, "no longer streamed"); continue; }
        mir_apply(m, s_play);
        vis_apply(m);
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
    /* A bound event boss may later be defeated after it is real again, outside mir_kill_boss. Keep a
     * suppress-by-default marker; defeat_hook refreshes it from the final killer before cleanup. */
    if (m->bound && m->boss) boss_drop_rule_set(a, 0);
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
        if (m->formChanged && m->scriptTask && child_task(task, NULL, ctx) == m->scriptTask) {
            /* v10: the parked script is the old form's. As ScriptedAction11 (+0x8F839..+0x8F848): ctx flag
             * 0x1000 makes the old runner end itself (MonsterScript_RunnerTick sets its task's 0x100), and a
             * new one loads the new form's script (stats +84, set by Actor_RecomputeAllStats) */
            AT(uint32_t, ctx, CTX_FLAGS) |= 0x1000;
            AT(void *, m->scriptTask, T_TICK) = RF4(MON_RVA_MonsterScript_RunnerTick);
            if (stats && AT(int32_t, stats, S_AI_SCRIPT) != -1) {
                void *args[4];
                args[0] = task;
                args[1] = a;
                args[2] = m->boss ? NULL : leader;
                args[3] = (void *)(uintptr_t)1;
                ((ScriptSpawnFn)RF4(MON_RVA_MonsterScript_SpawnTask))(args);
            }
        } else if (m->scriptTask && child_task(task, NULL, ctx) == m->scriptTask) {
            AT(void *, m->scriptTask, T_TICK) = RF4(MON_RVA_MonsterScript_RunnerTick);
            ((CtxFn)RF4(MON_RVA_MonsterScript_ResetContextState))(ctx);
            AT(uint8_t *, ctx, CTX_TARGET) = NULL;
            if (!m->boss) {                     /* a boss keeps its own script's leader and mode */
                AT(uint8_t *, ctx, CTX_LEADER) = leader;
                AT(uint32_t, ctx, CTX_FLAGS) |= CTXF_WILD;
            }
        } else if (stats && AT(int32_t, stats, S_AI_SCRIPT) != -1) {
            void *args[4];
            args[0] = task;
            args[1] = a;
            args[2] = m->boss ? NULL : leader;  /* a boss: as ProcDungeon's spawn descriptor (no leader) */
            args[3] = (void *)(uintptr_t)1;     /* mode 1 = wild (ctx +0x28 bit 3) */
            ((ScriptSpawnFn)RF4(MON_RVA_MonsterScript_SpawnTask))(args);
        }
    }
    /* spawn class (flags >> 24 & 7: a task ticks while it is not below the pool's pause level) 2, as
     * Actor_SpawnFromSpawnDescriptor (+0x1E9360) leaves a Gen monster; a mirror got its parent's class
     * (Task_Spawn copies the parent's 0x7000000) | 2 (Actor_SpawnAtPos +0x15A4E0). A bound copy (own scene
     * monster or event boss) keeps the class its own spawn gave it (EventActorMng_Tick +0x1D36A0 spawns a
     * scene monster as a plain mirror is spawned; an event boss's spawner may differ): we never changed it */
    if (!m->bound) AT(uint32_t, task, T_FLAGS) = (AT(uint32_t, task, T_FLAGS) & ~0x5000000u) | 0x2000000u;
    for (i = 0; i < m->nkeep; i++) ((ReleaseFn)RF4(MON_RVA_nsFileArchive_Release))(m->keep[i], 0);
    m->nkeep = 0;
    hp_rebase(m);   /* hpscale: its own recomputes keep the streamed max HP */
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
    int arcId;
    if (maze_room(room_id())) {
        /* a maze gate (cell type 9) comes from whatever Gen archive gate_mng +112 last held: no record
         * to rebuild it from. Its monsters are adopted without it. */
        mp_log("monsters: gate id %u on a maze floor is not rebuilt", g->id);
        return NULL;
    }
    arcId = gen_archive_id(sel);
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
        if (g->hp_max > 0) {   /* hpscale: and the base that keeps it through Actor_RecomputeStats */
            int32_t extra = AT(int32_t, st, S_HP_MAX) - AT(int32_t, st, S_BASE_HP), nb = hps_rebase(g->hp_max, extra);
            hps_note(a, nb - AT(int32_t, st, S_BASE_HP));
            AT(int32_t, st, S_BASE_HP) = nb;
            AT(int32_t, st, S_HP_MAX) = g->hp_max;
        }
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
    int i, g, nMon = 0, nGate = 0, maze = !parkedOnly && maze_room(room_id()), cellDone = 0;
    if (maze) {
        uint8_t *cell = cur_cell();
        cellDone = cell && CELL_DONE(*cell & 0xF);
        /* The handoff's SPAWNED bit can precede ProcDungeon's actual cell spawn by a frame.
         * The old authority's cell marker is the completion signal; do not lose our queued request. */
        if (!cellDone && s_streamFrom >= 0 && s_streamFrom < MON_PLAYERS && peer_on_room(s_streamFrom)
            && (s_peers[s_streamFrom].cell & 0x80))
            cellDone = CELL_DONE(s_peers[s_streamFrom].cell & 0xF);
        if (!cellDone) spawned = 0;
    }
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
    /* 2. bosses, in place (own event bosses and spawned mirrors alike) */
    for (i = 0; i < MAX_MIR; i++) {
        Mir *m = &s_mir[i];
        const MonState *s;
        uint8_t *a = m->actor, gen;
        int id;
        if (!a || m->released || !is_boss_id(m->id)) continue;
        if (parkedOnly ? !m->parked : (m->parked || m->epoch != epoch)) continue;
        if (actor_gone(a)) { m->released = 1; continue; }
        s = mir_newest(m);
        if (s && (s->flags & MSF_DYING)) {
            send_event_raw(m->id, m->gen, m->chr, MON_NOBODY, AT(int32_t, a, A_X), AT(int32_t, a, A_Y), ME_KILL);
            mir_kill(m, MON_NOBODY);
            continue;
        }
        id = m->id;
        gen = m->gen;
        if (s_trk[id].actor) { mir_remove(m, "boss id taken"); continue; }
        promote_restore(m, a);
        memset(m, 0, sizeof *m);
        trk_begin(id, a, -1, gen);
        s_trk[id].adopted = 1;
        s_trk[id].spawnTick = s_tick - 60;
        nMon++;
    }
    /* 3. monsters, in place */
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
    if (spawned || nGate || nMon || cellDone) { s_stashSel = 0; s_spawned = 1; }
    else if (maze) { if (!s_stashSel) s_stashSel = room_id(); s_spawned = 0; }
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
            /* a boss is never destroyed here (its event waits for it): it stays real and untracked */
            if (a && trk_in_slot(i) && t->boss) boss_unwrap(a);
            else if (a && !t->killSent && trk_in_slot(i) && !actor_gone(a)) ((ActorFn)RF4(MON_RVA_Task_MarkForDestruction))(a);
            t->actor = NULL; t->killSent = 0; t->gone = 0;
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
        if (t->boss) { boss_unwrap(a); m->boss = 1; m->bound = 1; }   /* this PC's own boss */
        else if (monspawn_track(a)) m->bound = 1;   /* monspawn.c: own scene monster, its scene may address it */
        mir_save_orig(m);
        if (t->forcedNear) m->had40 = t->hadNearBit;
        if (is_gate_id(i)) {                      /* the gate keeps its slot; its wave logic stops */
            m->behTask = child_task(task, RF4(MON_RVA_Companion_TickAI), NULL);
            if (m->behTask) AT(void *, m->behTask, T_TICK) = (void *)mir_noop;
        } else {
            uint8_t *ctx = AT(uint8_t *, a, A_AI_CTX);
            m->inKill = gm && t->slot >= 0 && t->slot < 10 && AT(uint8_t *, gm, GM_KILL + 8 * t->slot) == a;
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
    for (i = 1; i <= RB_N; i++) if (b == s_hurt[i]) return auth_puppet_hit(a, b, i);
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

/* v5: a thrown item touched mirror m: the item's record goes to the authority (inside HitTask_Tick: queued).
 * v7: also a hand-fed item (flags MIF_GIVEN, from give_use_hook inside the player's tick: queued). */
static void send_item(Mir *m, const uint8_t *item, uint8_t flags)
{
    uint8_t buf[sizeof(MonMsgHdr) + sizeof(MonItem)];
    MonItem *t = (MonItem *)(buf + sizeof(MonMsgHdr));
    uint8_t *st = party(0) ? AT(uint8_t *, party(0), A_STATS) : NULL;
    fill_hdr((MonMsgHdr *)buf, MK_ITEM, s_echo ? 0 : s_streamFrom, s_echo ? 1 : me_player());
    memset(t, 0, sizeof *t);
    t->id = (uint8_t)m->id;
    t->gen = m->gen;
    t->giver_level = st ? AT(uint16_t, st, S_LEVEL) : 1;
    t->innate = AT(uint32_t, item, A_AILMENTS);
    memcpy(t->rec, item + A_ITEM_REC, sizeof t->rec);
    t->flags = flags;
    send_msg(buf, sizeof buf, 1, 1);
    mp_log("monsters: item %u %s mirror id %d sent to the authority", AT(uint16_t, item, A_ITEM_REC) & 0x7FF,
           (flags & MIF_GIVEN) ? "given to" : "thrown at", m->id);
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
    {   /* lvlscale: the roll sees a raised monster's natural level */
        uint16_t lv = lvs_tame_push(mon);
        int16_t r = ((RollFn)RF4(MON_RVA_MonsterTame_Roll))(mon, item);
        lvs_tame_pop(mon, lv);
        return r;
    }
}

/* v7: Player_TickFieldInteraction's give in hand (+0x166DC4..+0x166E2E) calls Item_UseOnActor(target,
 * held item actor +0x108) at +0x166DCE, then rolls the tame (+0x166E0F, tame_roll_hook) unless the
 * target is busy, the call returned 2, the target has flag 0x8000 or the game state has 0x401000, and
 * spends the item (Player_DecrementItemStackAfterUse +0x166E2E) in every case. On a mirror the item's
 * effect would land on the local copy (healed HP is overwritten by the stream, but a status condition
 * or HP 0 could start the faint sequence on it), and only the roll went to the authority (MK_TAME).
 * Now the item goes to the authority as a thrown one does (MK_ITEM, MIF_GIVEN: Item_UseOnActor and the
 * roll on the real monster, MK_TAME_RESULT back) and 2 is returned, so the caller skips its local roll
 * and spends the item as usual. The give's checks before the call (not busy, not asleep +0xB4 bit 0x08,
 * not in the falling-death tick) ran on the mirror here; the authority repeats them on its monster. */
static uint16_t __fastcall give_use_hook(uint8_t *victim, uint8_t *item)
{
    Mir *m;
    if (s_ok && s_okItem && victim && item && mp_world_ready() && (s_role == ROLE_MIRROR || s_echo)
        && (m = mir_by_actor(victim)) != NULL && !m->released && !m->parked) {
        send_item(m, item, MIF_GIVEN);
        return 2;
    }
    return ((ItemUseFn)RF4(MON_RVA_Item_UseOnActor))(victim, item);
}

/* Player_TickBrushOrShearPet: petting a wild mirror bumps the authority's counter */
static char __fastcall tame_pet_hook(uint8_t *actor)
{
    Mir *m;
    if (mirror_for_tame(actor, &m)) { send_tame(m, MT_PET, 0, 0); return 1; }
    return ((PetFn)RF4(MON_RVA_MonsterFarm_HandlePet))(actor);
}

/* authority: MonsterTame_RollAttemptWithItem on monster a with item record rec, the giver's level in
 * place of this player's (the roll's level gap); the result goes back to the giver. Tamed (> 180):
 * the giver's PC finishes it on its own copy (barn entry, naming, companion); here the monster goes
 * silently and every mirror gets DESPAWN. Refused (24..179): the eat / shake-off reaction, streamed. */
static int16_t tame_roll_on(uint8_t *a, uint8_t *rec, uint16_t giver_level, int from, const MonTame *t)
{
    uint8_t *ms = AT(uint8_t *, party(0), A_STATS);
    uint16_t lv0 = AT(uint16_t, ms, S_LEVEL);
    int16_t roll;
    AT(uint16_t, ms, S_LEVEL) = giver_level;
    {   /* lvlscale: the roll sees a raised monster's natural level */
        uint16_t lv = lvs_tame_push(a);
        roll = ((RollFn)RF4(MON_RVA_MonsterTame_Roll))(a, rec);
        lvs_tame_pop(a, lv);
    }
    AT(uint16_t, ms, S_LEVEL) = lv0;
    send_tame_result(from, t, roll);
    if (roll > 180) ((ActorFn)RF4(MON_RVA_Task_MarkForDestruction))(a);
    else if (roll >= 0) ((StashFn)RF4(MON_RVA_MonsterTame_Stash))(a, (uint16_t)roll);
    return roll;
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
    if (!ng_item_id_ok(t->item)) {   /* secgame: MonsterTame_Roll reads the item's tables by the id */
        NG_LOG_LIMITED("monsters: player %d fed id %d item %u (not an item id); refused", e->from, t->id, t->item);
        if (t->kind == MT_ITEM) send_tame_result(e->from, t, -1);
        return 1;
    }
    {
        uint8_t fake[28];
        int16_t roll;
        memset(fake, 0, sizeof fake);
        AT(uint16_t, fake, 0) = t->item;
        fake[4] = t->item_level;
        ms = AT(uint8_t *, me, A_STATS);
        if (!ms) return 1;
        roll = tame_roll_on(a, fake, t->giver_level, e->from, t);
        mp_log("monsters: player %d fed id %d (item %u): roll %d", e->from, t->id, t->item, roll);
    }
    return 1;
}

/* v5, authority: a thrown item from player e->from touched the mirror of tracked monster e->m.id.
 * Runs what Combat_IsImmuneToHit's monster branch (+0xA40F0) runs on the real monster: the early outs
 * (asleep +0xB4 bit 0x08, the falling-death tick, flags 0x10000 / 0x80, not a monster, busy:
 * Npc_IsBusyOrInaccessible), Item_UseOnActor(monster, item actor) (+0xB4150: heal, thrown damage,
 * stat and status effects, the item's own sound and fx, a death at HP 0) with an item actor rebuilt
 * from the record (Item_UseOnActor reads only its flags +16, status word +180 and record +380..+407),
 * the hit sound, and the tame roll under the branch's conditions (ids 0..9 only, as MK_TAME). The
 * result streams. 1 = finished. */
static int apply_item(const InItem *e)
{
    const MonItem *t = &e->m;
    Trk *k = t->id < MON_IDS ? &s_trk[t->id] : NULL;
    uint8_t *a, *me = party(0), fake[ACTOR_BYTES];
    MonTame r;
    uint32_t fl;
    int tameable = t->id < MON_GATE_ID0, given = (t->flags & MIF_GIVEN) != 0;
    uint16_t used;
    int32_t hp0;
    memset(&r, 0, sizeof r);
    r.id = t->id;
    r.gen = t->gen;
    r.kind = MT_ITEM;
    r.item = (uint16_t)(AT(uint16_t, t->rec, 0) & 0x7FF);
    if (!k || !k->actor || k->killSent || k->gone || k->gen != t->gen || s_role != ROLE_AUTH) {
        if (tameable) send_tame_result(e->from, &r, -1);
        return 1;
    }
    if (!ng_item_id_ok(r.item)) {   /* secgame: Item_UseOnActor (+0xB4150) indexes the item tables by it */
        NG_LOG_LIMITED("monsters: player %d's item %u on id %d is not an item id; refused", e->from, r.item, t->id);
        if (tameable) send_tame_result(e->from, &r, -1);
        return 1;
    }
    a = k->actor;
    if (!field_ok() || actor_paused(a) || !me) return 0;
    fl = AT(uint32_t, a, A_FLAGS);
    /* v7: a hand-fed item (MIF_GIVEN) has the give path's checks (Player_TickFieldInteraction before
     * +0x166DCE: busy, asleep, falling death); flags 0x10080 / no flag 4 are the throw branch's */
    if (actor_gone(a) || hp_of(a) <= 0 || (AT(uint32_t, a, A_AILMENTS) & 8) || tick_of(a) == RF4(MON_RVA_Actor_TickFallingDeathAnim)
        || (!given && ((fl & 0x10080) || !(fl & 4))) || ((ActorU16Fn)RF4(MON_RVA_Npc_IsBusyOrInaccessible))(a)) {
        mp_log("monsters: item %u from player %d on id %d not used (asleep, busy, dying or not a plain monster)", r.item, e->from, t->id);
        if (tameable) send_tame_result(e->from, &r, -1);
        return 1;
    }
    memset(fake, 0, sizeof fake);
    AT(uint32_t, fake, A_FLAGS) = 0x10;
    AT(uint32_t, fake, A_AILMENTS) = t->innate;
    memcpy(fake + A_ITEM_REC, t->rec, sizeof t->rec);
    hp0 = hp_of(a);
    used = ((ItemUseFn)RF4(MON_RVA_Item_UseOnActor))(a, fake);
    if (!given) ((SfxFn)RF4(MON_RVA_Sfx_PlayAtWorldPos))(0x100224Bu, AT(int32_t, a, A_X), AT(int32_t, a, A_Y), 1.0f);   /* the throw's hit sound */
    mp_log("monsters: player %d's item %u %s id %d: result %u, HP %d -> %d", e->from, r.item, given ? "given to" : "used on",
           t->id, used, hp0, hp_of(a));
    if (!tameable) return 1;
    /* the roll's conditions: the give path's after +0x166DCE (not busy, result != 2, no flag 0x8000,
     * game state without 0x401000); the throw branch also skips a monster whose tame reaction runs */
    if ((given || tick_of(a) != RF4(MON_RVA_MonsterTame_TickReaction)) && !((ActorU16Fn)RF4(MON_RVA_Npc_IsBusyOrInaccessible))(a)
        && used != 2 && !(gsf() & 0x401000) && !(AT(uint32_t, a, A_FLAGS) & 0x8000) && AT(uint8_t *, me, A_STATS)) {
        uint8_t rec[28];
        memcpy(rec, t->rec, sizeof rec);
        mp_log("monsters: player %d's item %u on id %d: tame roll %d", e->from, r.item, t->id,
               tame_roll_on(a, rec, t->giver_level, e->from, &r));
    } else {
        send_tame_result(e->from, &r, -1);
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
        hps_unscale(a, "tamed");   /* hpscale: the stream's scaled HP is the authority's, not a companion's */
        lvs_unscale(a, "tamed");   /* lvlscale: and its natural level and stats */
        ((StashFn)RF4(MON_RVA_MonsterTame_Stash))(a, (uint16_t)s_tameOk[i].roll);
        mp_log("monsters: tamed id %d: finishing it here", s_tameOk[i].id);
    }
    s_tameOkN = 0;
}

static void run_items(void)
{
    int i, n = s_inItemN, nk = 0;
    InItem keep[IN_Q];
    for (i = 0; i < n; i++) {
        InItem *e = &s_inItem[i];
        if (apply_item(e)) continue;
        if (s_tick - e->t > IN_TIMEOUT) {
            if (e->m.id < MON_GATE_ID0) {
                MonTame r;
                memset(&r, 0, sizeof r);
                r.id = e->m.id;
                r.gen = e->m.gen;
                send_tame_result(e->from, &r, -1);
            }
            continue;
        }
        keep[nk++] = *e;
    }
    memcpy(s_inItem, keep, nk * sizeof keep[0]);
    s_inItemN = nk;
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
    int maze = maze_room(room_id());
    /* s_role / s_settle are the room monsters_tick last saw: on a new room's first ticks they are still the
     * old room's (a settled authority), and the request went to the game unwithheld before any role here */
    if (s_ok && work && (!maze || s_okMaze) && !(s_role == ROLE_AUTH && s_settle >= SETTLE_TICKS && s_room == room_id())) {
        uint16_t sel = AT(uint16_t, work, GM_SELECTOR);
        if (sel) { s_stashSel = sel; AT(uint16_t, work, GM_SELECTOR) = 0; }
    }
    /* maze: while the cell's contents are withheld (or the authority's stream has not arrived), the
     * countdown stays up: with the selector 0 ProcDungeon_SpawnRoomContentsByCellType does nothing,
     * and MonsterGate_TickSpawnUntilClearedThenSetFlag does not see an empty room and open the doors */
    if (s_ok && work && maze && s_okMaze && s_mazeHold && AT(uint32_t, work, GM_DELAY) < 2) AT(uint32_t, work, GM_DELAY) = 2;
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
        /* maze: the cell's contents spawn from the countdown branch (counter 2 -> 1 on the next tick) */
        if (maze_room(s_stashSel) && AT(uint32_t, gm, GM_DELAY) < 2) AT(uint32_t, gm, GM_DELAY) = 2;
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
        /* maze: every monster of the cell (the authority's are streamed); never chests or bosses */
        if (a && !mir_by_actor(a) && (gate_member(gm, a) || (maze_room(room_id()) && share_filter(a))) && !actor_gone(a))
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
    s_askAdopt = 0;
    if (r == ROLE_MIRROR) { s_playValid = 0; s_newest = 0; }   /* stamps are per authority */
    /* per mirror term: a boss state that waited for its own actor (s_newest restarts at 0, so an old one
     * never looks stale and was bound from a former term's state), a tame success that arrived just before
     * an adoption (finish_tames, back on a mirror later, promoted whatever mirror then had that id and gen
     * and tamed it here) and the reaction timers of those mirrors */
    memset(s_bossPend, 0, sizeof s_bossPend);
    s_tameOkN = 0;
    tame_reaction_reset();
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
static int peer_on_room(int p)   { return peer_rx_fresh(p) && s_peers[p].room == room_id() && s_peers[p].place == place_now(); }

/* is player p still simulating my room? Its presence decides when fresh, else its stream */
static int streamer_alive(int p)
{
    if (p < 0 || p >= MON_PLAYERS) return 0;
    if (s_echo) return 1;
    if (peer_rx_fresh(p)) return peer_on_room(p) && (s_peers[p].flags & MPF_AUTH);
    return s_tick - s_lastRx < PEER_FRESH;
}

static int force_mirror(void)   /* test switch (DESIGN.md 9c): never simulate while another player is here */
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

/* asked: on c's MK_WANT (its town-event / quest / story scene has a fight here), not a pause handoff */
static void handoff_to(int c, int asked)
{
    uint8_t buf[sizeof(MonMsgHdr) + sizeof(MonHandoff)];
    MonHandoff *hf = (MonHandoff *)(buf + sizeof(MonMsgHdr));
    capture_and_send(1);
    capture_gates(1);
    fill_hdr((MonMsgHdr *)buf, MK_HANDOFF, c, me_player());
    memset(hf, 0, sizeof *hf);
    hf->epoch = s_epoch;
    hf->flags = (uint8_t)((s_spawned ? MPF_SPAWNED : 0) | (asked ? MHOF_ASKED : 0));
    send_msg(buf, sizeof buf, 1, 0);
    if (asked) mp_log("monsters: room %u handed to player %d on its request (its scene's fight runs there)", room_id(), c);
    else mp_log("monsters: paused for %u ticks: room %u handed to player %d", s_pausedTicks, room_id(), c);
    demote_all(0);
    s_streamFrom = c;
    s_lastRx = s_tick;
    set_role_raw(ROLE_MIRROR, asked ? "handed over on request" : "handed off while paused");
}

/* v9: a scene runs here (not a plain villager talk: mp_local_scene(0)), or a fight this PC's town-event /
 * quest / story scene spawned is alive (monspawn_scene_fight): the place stays with this PC. Its scene
 * drives those actors (walks, waits, KillEventActor, its end conditions) and only this PC runs it. */
static int scene_hold(void)
{
    return mp_local_scene(0) || monspawn_scene_fight(0);
}

/* v9: a mirror asks for the place (MK_WANT) */
static void on_want(int from)
{
    int hold;
    if (s_role != ROLE_AUTH || s_echo || !field_ok()) return;
    hold = scene_hold();
    if (sf_grant_want(1, peer_on_room(from), hold, s_yieldTo >= 0)) { handoff_to(from, 1); return; }
    if (s_tick - s_holdLogAt >= 600) {
        s_holdLogAt = s_tick;
        mp_log("monsters: player %d asks for room %u (its scene's fight); kept: %s", from, room_id(),
               hold ? "a scene or a scene's fight runs here too" : "not on the place yet");
    }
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
        if (leaving_now()) return;               /* barrierkeep: fainted here; never takes the place now */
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
        /* barrierkeep (user report 2026-10-21: the player who started a barrier room fainted and every
         * monster vanished for the others): a fainted authority is warped away within seconds and its game
         * destroys its monsters with the room. Hand the place over now, while they still stand: final
         * states and gates, MK_HANDOFF, its monsters become mirrors in place (so nothing can report them
         * as despawned afterwards), and the successor adopts each one with its HP, position and AI, the
         * scene's monsters and bosses included; its own doors and flag 99 keep the room sealed until the
         * kill, which then clears the room there as in single player. Not held by a scene or a scene fight
         * of this PC (the fainting player's scene is over with the warp). */
        {
            int c = successor(me);
            if (sf_leave_handoff(1, leaving_now(), c, me)) {
                mp_log("monsters: this player fainted on room %u: handing the room to player %d before the warp", room_id(), c);
                handoff_to(c, 0);
                return;
            }
        }
        if (s_away && s_tick - s_roleSince >= HANDOFF_HOLD) {
            int c = successor(me), ok, hold;
            /* not to a player who just arrived: its entry scene is deciding right now whether a fight
             * runs here (events.c), and a handoff made it the authority of a fight it never saw: its
             * boss intro ran in full and froze it on a boss that went back to being a mirror (2026-10-21) */
            ok = c >= 0 && c != me && !(s_peers[c].flags & MPF_AWAY) && s_tick - s_peers[c].since >= HANDOFF_SETTLED;
            /* v9: not while this PC's scene runs or its town-event / quest / story fight lives: Yokmir
             * Forest's first visit handed the room over during the story scene, the other PC's Gen gate
             * spawned an orc at once and the scene then spawned its own (two orcs here, 2026-10-21) */
            /* barrierkeep: also while this PC's running scene can spawn event actors (a trap chest's ambush,
             * a boss intro; events_scene_spawns): handed over in the middle (the world pauses for the scene,
             * so the player counts as away after 60 ticks), the Water Ruins chest's later Minotaurs stayed
             * on the opener's PC alone and the others saw only the first (2026-10-21) */
            hold = ok && sf_pause_hold(mp_local_scene(0), monspawn_scene_fight(0) || events_scene_spawns());
            if (sf_pause_handoff(s_away, s_tick - s_roleSince, HANDOFF_HOLD, ok, hold)) handoff_to(c, 0);
            else if (hold && s_tick - s_holdLogAt >= 600) {
                s_holdLogAt = s_tick;
                mp_log("monsters: paused for %u ticks on room %u, kept: this PC's scene runs and its fight lives here", s_pausedTicks, room_id());
            }
        }
        break;
    case ROLE_MIRROR:
        if (leaving_now()) return;               /* barrierkeep: fainted here: the others adopt, not this PC */
        if (s_askAdopt) {                        /* v9: handed to us on our MK_WANT: adopt at once */
            int from = s_streamFrom;
            int spawned = from >= 0 && from < MON_PLAYERS
                       && ((s_peers[from].flags & MPF_SPAWNED)
                           || (s_peers[from].spRoom == room_id() && s_peers[from].spPlace == place_now()));
            s_askAdopt = 0;
            mp_log("monsters: player %d handed room %u to this PC on its request; adopting", from, room_id());
            adopt_all(s_askEpoch, spawned, 0);
            return;
        }
        if (streamer_alive(s_streamFrom)) return;
        if (s_tick - s_roleSince < SUCCESSION_GRACE && s_tick - s_lastRx < SUCCESSION_GRACE) return;
        {
            int s = successor(s_streamFrom);
            if (s == me) {
                int spawned = s_streamFrom >= 0 && s_streamFrom < MON_PLAYERS
                           && ((s_peers[s_streamFrom].flags & MPF_SPAWNED)
                               || (s_peers[s_streamFrom].spRoom == room_id() && s_peers[s_streamFrom].spPlace == place_now()));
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
                if (s_peers[from].room != h->room || s_peers[from].place != h->place || !s_peers[from].since) s_peers[from].since = s_tick ? s_tick : 1;
                s_peers[from].room = h->room;
                s_peers[from].place = h->place;
                s_peers[from].flags = p->flags;
                if (p->flags & MPF_SPAWNED) { s_peers[from].spRoom = h->room; s_peers[from].spPlace = h->place; }
                else if ((p->flags & MPF_AUTH) && s_peers[from].spRoom == h->room && s_peers[from].spPlace == h->place)
                    s_peers[from].spRoom = 0, s_peers[from].spPlace = 0;   /* a new term there, not spawned yet */
                s_peers[from].stream = p->stream;
                s_peers[from].cell = p->cell;
                s_peers[from].busy = (p->flags & MPF_AUTH) ? p->busy : 0;
            }
            return;
        }
        if (h->to != MON_NOBODY && h->to != me) return;
        if (h->room != room_id() || h->place != place_now()) {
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
    case MK_VIS:
        if (s_role == ROLE_MIRROR || echoSide) on_vis(msg, len);
        break;
    case MK_EFFECT:
        if (s_role == ROLE_MIRROR || echoSide) on_effect(msg, len, 0);
        break;
    case MK_ACTION:
        if (s_role == ROLE_MIRROR || echoSide) on_effect(msg, len, 1);
        break;
    case MK_NUMBER:
        if (s_role == ROLE_MIRROR || echoSide) on_number(msg, len);
        break;
    case MK_HANDOFF:
        /* the authority stopped (paused): it no longer streams; role_tick elects the successor now */
        if (!echoSide && len >= (int)(sizeof *h + sizeof(MonHandoff)) && from >= 0 && from < MON_PLAYERS) {
            const MonHandoff *hf = (const MonHandoff *)(msg + sizeof *h);
            s_peers[from].rx = s_tick ? s_tick : 1;
            s_peers[from].room = h->room;
            s_peers[from].place = h->place;
            s_peers[from].flags = (uint8_t)((s_peers[from].flags & ~MPF_AUTH) | MPF_AWAY | (hf->flags & MPF_SPAWNED));
            if (s_role == ROLE_MIRROR && from == s_streamFrom) { s_roleSince = s_tick - SUCCESSION_GRACE; s_lastRx = s_tick - SUCCESSION_GRACE; }
            /* v9: our MK_WANT was granted: adopt now (role_tick), not after an election among everyone */
            if (s_role == ROLE_MIRROR && from == s_streamFrom && (hf->flags & MHOF_ASKED)) { s_askAdopt = 1; s_askEpoch = hf->epoch; }
            NG_LOG_LIMITED("monsters: player %d handed room %u over (epoch %08X%s)", from, h->room, hf->epoch,
                   (hf->flags & MHOF_ASKED) ? ", on this PC's request" : "");
        }
        break;
    case MK_WANT:
        if (!echoSide && from >= 0 && from < MON_PLAYERS && from != me) on_want(from);
        break;
    case MK_EACTORS:   /* v11: another PC's event actors (monspawn.c; any role) */
        if (echoSide) monspawn_on_actors(1, msg, len, 1);
        else if (from >= 0 && from < MON_PLAYERS && from != me) monspawn_on_actors(from, msg, len, 0);
        break;
    case MK_TAME:
        if (len >= (int)(sizeof *h + sizeof(MonTame)) && s_inTameN < IN_Q) {
            InTame *e = &s_inTame[s_inTameN++];
            e->m = *(const MonTame *)(msg + sizeof *h);
            e->from = from;
            e->t = s_tick;
        }
        break;
    case MK_ITEM:
        if (len >= (int)(sizeof *h + sizeof(MonItem)) && s_inItemN < IN_Q) {
            InItem *e = &s_inItem[s_inItemN++];
            e->m = *(const MonItem *)(msg + sizeof *h);
            e->from = from;
            e->t = s_tick;
        }
        break;
    case MK_TAME_RESULT:
        if (len >= (int)(sizeof *h + sizeof(MonTameResult))) {
            const MonTameResult *r = (const MonTameResult *)(msg + sizeof *h);
            if (r->roll >= 0) tame_reaction_show(r);   /* the heart the authority's monster shows */
            if (r->roll > 180 && s_tameOkN < 4) s_tameOk[s_tameOkN++] = *r;
            else NG_LOG_LIMITED("monsters: tame of id %d %s (roll %d)", r->id, r->roll < 0 ? "not possible" : "refused", r->roll);
        }
        break;
    }
}

/* The tame reaction's visible part on the feeder's PC: MonsterTame_StashRollResultAndBeginReaction
 * (+0x15E770) shows emote 27 (the popping heart, Actor_ShowEmote +0xA52E0) for every attempt and holds
 * the monster for `roll` frames; MonsterTame_TickReactionAndFinalize then plays the shake-off sound
 * 0x10022CB on a failure (a success is finished here by the tame path). The authority's real monster
 * does all of it there; the mirror here showed nothing. */
#define MON_RVA_Actor_ShowEmote 0xA52E0
#define TAME_FAIL_SFX           0x10022CBu
/* IDB name Npc_StopAnimAndClearOutfitOverride: (actor, emote) spawns action 0x8F with the emote, 0 clears */
static const uint8_t k_sigEmote[10] = { 0x48,0x89,0x5C,0x24,0x10,0x57,0x48,0x81,0xEC,0xB0 };
static int s_okEmote;
static struct { uint8_t id, gen, fail, on; uint32_t at; } s_tameShow[4];
static void tame_reaction_show(const MonTameResult *r)
{
    Mir *m = r->id < MON_IDS ? mir_live(r->id) : NULL;
    int i;
    if (!s_okEmote || !m || m->gen != r->gen || !m->actor || actor_gone(m->actor)) return;
    __try { ((void (__fastcall *)(void *, int))RF4(MON_RVA_Actor_ShowEmote))(m->actor, 27); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    for (i = 0; i < 4; i++) if (!s_tameShow[i].on) break;
    if (i == 4) return;
    s_tameShow[i].on = 1; s_tameShow[i].id = r->id; s_tameShow[i].gen = r->gen;
    s_tameShow[i].fail = r->roll <= 180;
    s_tameShow[i].at = s_tick + (r->roll < 24 ? 24 : r->roll);
}
static void tame_reaction_reset(void) { memset(s_tameShow, 0, sizeof s_tameShow); }
static void tame_reaction_tick(void)
{
    int i;
    for (i = 0; i < 4; i++) {
        Mir *m;
        if (!s_tameShow[i].on || (int32_t)(s_tick - s_tameShow[i].at) < 0) continue;
        s_tameShow[i].on = 0;
        m = mir_live(s_tameShow[i].id);
        if (!m || m->gen != s_tameShow[i].gen || !m->actor || actor_gone(m->actor)) continue;
        __try {
            ((void (__fastcall *)(void *, int))RF4(MON_RVA_Actor_ShowEmote))(m->actor, 0);
            if (s_tameShow[i].fail)
                ((SfxFn)RF4(MON_RVA_Sfx_PlayAtWorldPos))(TAME_FAIL_SFX, AT(int32_t, m->actor, A_X), AT(int32_t, m->actor, A_Y), 1.0f);
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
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
            if (t->slot < 0) {                    /* a boss: out of the kill list if it is there */
                int k;
                for (k = 0; k < 10; k++)
                    if (AT(uint8_t *, gm, GM_KILL + 8 * k) == t->actor) { AT(uint8_t *, gm, GM_KILL + 8 * k) = NULL; if (AT(uint8_t, gm, GM_COUNT)) AT(uint8_t, gm, GM_COUNT)--; }
            } else if (t->slot < 10) { AT(uint8_t *, gm, GM_KILL + 8 * t->slot) = NULL; if (AT(uint8_t, gm, GM_COUNT)) AT(uint8_t, gm, GM_COUNT)--; }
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

/* ================================================================ maze floors (v3) */

/* mirror: the authority populated our shared cell (Dungeon_MarkCurrentCellPopulated: types
 * 2/6/8/9/11 -> 1, 10 -> 4). Copy its type, so this PC never populates the cell itself later (an
 * adoption, a revisit) and its door barriers treat it as done. */
static void maze_cell_sync(void)
{
    const Peer *p;
    uint8_t *c = cur_cell(), t;
    if (!c || s_streamFrom < 0 || s_streamFrom >= MON_PLAYERS) return;
    p = &s_peers[s_streamFrom];
    if (!peer_on_room(s_streamFrom) || !(p->cell & 0x80)) return;
    t = (uint8_t)(p->cell & 0xF);
    if (!CELL_DONE(t) || (*c & 0xF) == t) return;
    mp_log("monsters: maze cell %d populated by player %d: type %u -> %u", (int)(c - dung()), s_streamFrom, *c & 0xF, t);
    *c = (uint8_t)((*c & 0xF0) | t);
}

/* v4: runs are keyed by (host daily seed, area, run number) */
static RunEnt *run_find(uint32_t day, uint16_t mode, uint16_t run)
{
    int i;
    for (i = 0; i < RUNS; i++)
        if ((s_runs[i].r.flags & MRUN_VALID) && s_runs[i].r.day_seed == day && s_runs[i].r.mode == mode
            && s_runs[i].r.run == run) return &s_runs[i];
    return NULL;
}
static RunEnt *run_slot(uint32_t day, uint16_t mode, uint16_t run)
{
    RunEnt *e = run_find(day, mode, run), *old = NULL;
    uint32_t today = RF4V(uint32_t, MON_RVA_g_calendarDailyRandomSeed);
    int i;
    if (e) return e;
    for (i = 0; i < RUNS; i++) if (!(s_runs[i].r.flags & MRUN_VALID)) return &s_runs[i];
    for (i = 0; i < RUNS; i++) if (s_runs[i].r.day_seed != today) return &s_runs[i];   /* an older day's */
    for (i = 0; i < RUNS; i++)                                                          /* today's lowest run number */
        if (!old || s_runs[i].r.run < old->r.run) old = &s_runs[i];
    return old;
}
/* the highest run number of (day, area) this PC knows of: records and the runs players are on now */
static uint16_t run_latest(uint32_t day, uint16_t mode)
{
    uint16_t best = 0;
    int i;
    for (i = 0; i < RUNS; i++)
        if ((s_runs[i].r.flags & MRUN_VALID) && s_runs[i].r.day_seed == day && s_runs[i].r.mode == mode && s_runs[i].r.run > best)
            best = s_runs[i].r.run;
    for (i = 0; i < MON_PLAYERS; i++)
        if (s_peerRun[i].rx && s_peerRun[i].mode == mode && s_peerRun[i].run > best) best = s_peerRun[i].run;
    return best;
}
/* the run another player is on in this area right now (0 = none): entering then joins it */
static uint16_t run_live(uint16_t mode)
{
    uint16_t best = 0;
    int i;
    for (i = 0; i < MON_PLAYERS; i++)
        if (i != me_player() && s_peerRun[i].rx && s_tick - s_peerRun[i].rx < PEER_RUN_FRESH
            && s_peerRun[i].mode == mode && s_peerRun[i].run > best) best = s_peerRun[i].run;
    return best;
}

/* the run's seed: the host's synced daily seed, the area and the run number (every PC computes the same) */
static uint32_t run_seed(uint32_t day, uint16_t mode, uint16_t run)
{
    uint32_t h = fnv32(fnv32(fnv32(2166136261u, day), 0x4D5A0000u | mode), run);
    return h ? h : 1;
}

/* Dungeon_SpawnTaskAndInitForArea, just before its generator call: the agreed seed and run inputs.
 * v4: a player entering an area where another player is on a run joins that run; otherwise a new run
 * starts (number = the highest known + 1), so re-entering gives a new layout. */
static void maze_apply_run(uint8_t *dw)
{
    uint32_t day = RF4V(uint32_t, MON_RVA_g_calendarDailyRandomSeed);
    uint16_t mode = dung_mode(), run = run_live(mode);
    RunEnt *e = run ? run_find(day, mode, run) : NULL;
    if (e) {
        AT(uint64_t, dw, DW_LCG) = AT(uint64_t, dw, DW_SEED) = e->r.seed;
        AT(uint32_t, dw, DW_ROOMS) = e->r.rooms_q12;
        AT(uint32_t, dw, DW_GROW) = e->r.grow;
        AT(uint32_t, dw, DW_LEVEL) = e->r.level;
        s_curRun.mode = mode; s_curRun.run = run;
        mp_log("monsters: maze area %u: joining run %u of day %08X (%s): seed %08X, rooms %u, level %u", mode, run, day,
               (e->r.flags & MRUN_CANON) ? "host" : "own proposal", e->r.seed, e->r.rooms_q12 >> 12, e->r.level & 0xFFFF);
        return;
    }
    if (!run) run = (uint16_t)(run_latest(day, mode) + 1);   /* else: a live run whose record has not arrived */
    e = run_slot(day, mode, run);
    memset(e, 0, sizeof *e);
    e->r.day_seed = day;
    e->r.mode = mode;
    e->r.run = run;
    e->r.seed = run_seed(day, mode, run);
    e->r.rooms_q12 = AT(uint32_t, dw, DW_ROOMS);
    e->r.grow = AT(uint32_t, dw, DW_GROW);
    e->r.level = AT(uint32_t, dw, DW_LEVEL);
    e->r.flags = (uint8_t)(MRUN_VALID | (me_player() == 0 ? MRUN_CANON : 0));
    e->sendPending = 1;                          /* host: the decision; guest: a proposal */
    AT(uint64_t, dw, DW_LCG) = AT(uint64_t, dw, DW_SEED) = e->r.seed;
    s_curRun.mode = mode; s_curRun.run = run;
    mp_log("monsters: maze area %u: run %u of day %08X (%s): seed %08X, rooms %u, level %u", mode, run, day,
           me_player() == 0 ? "decided here" : "proposed to the host", e->r.seed, e->r.rooms_q12 >> 12, e->r.level & 0xFFFF);
}

/* zero the stack below this frame: the generator reads entries of its path array (rsp+0x40, 32 B)
 * that a dead-end walk step never wrote, so leftover stack bytes would pick different cells */
static __declspec(noinline) void stack_scrub(void)
{
    volatile uint8_t b[2048];
    int i;
    for (i = 0; i < (int)sizeof b; i++) b[i] = 0;
}

/* the generator with a deterministic environment: the floor guardian pick
 * (Dungeon_PickAccessoryEncounterId + Dungeon_RollSpawnLevel) draws from the GLOBAL gameplay LCG, so
 * that is seeded from the layout LCG for the call and restored afterwards */
static uint16_t maze_generate(uint8_t *dw)
{
    uint64_t saved = RF4V(uint64_t, MON_RVA_g_mmixRandomState);
    uint16_t r;
    RF4V(uint64_t, MON_RVA_g_mmixRandomState) = AT(uint64_t, dw, DW_LCG) * 0x9E3779B97F4A7C15ull + AT(uint16_t, dw, DW_FLOOR);
    stack_scrub();
    r = ((GenFn)RF4(MON_RVA_Dungeon_GenerateLayout))(dw);
    RF4V(uint64_t, MON_RVA_g_mmixRandomState) = saved;
    s_genCount++;
    mp_log("monsters: maze floor %u of area %u generated (start cell %u,%u, boss %u/%u)", AT(uint16_t, dw, DW_FLOOR), dung_mode(),
           AT(uint16_t, dw, DW_CELL_X), AT(uint16_t, dw, DW_CELL_Y), AT(uint16_t, dw, 180), AT(uint16_t, dw, 182));
    return r;
}
static uint16_t __fastcall gen_init_hook(uint8_t *dw)
{
    if (dw) maze_apply_run(dw);
    return dw ? maze_generate(dw) : 0;
}
static uint16_t __fastcall gen_floor_hook(uint8_t *dw)
{
    return dw ? maze_generate(dw) : 0;
}

int monsters_place_poll(MsgPlace *out)
{
    uint32_t place, today;
    uint16_t room;
    int i;
    if (!s_ok || !out || s_echo || !mp_world_ready()) return 0;
    memset(out, 0, sizeof *out);
    room = room_id();
    place = place_now();
    out->room = room;
    out->place = place;
    if (s_curRun.run && !dung()) s_curRun.run = 0;   /* left the procedural dungeon */
    out->in_mode = s_curRun.mode;
    out->in_run = s_curRun.run;
    {
        uint8_t *c = s_okMaze ? cur_cell() : NULL;
        out->run.cell = (uint8_t)(c ? 0x80 | (*c & 0xF) : 0);
    }
    /* run records: proposals (guest) and decisions (host) first */
    for (i = 0; i < RUNS; i++)
        if (s_runs[i].sendPending && (s_runs[i].r.flags & MRUN_VALID)) {
            uint8_t cell = out->run.cell;
            s_runs[i].sendPending = 0;
            out->run = s_runs[i].r;
            out->run.cell = cell;
            s_placeSent = place; s_placeSentRoom = room; s_placeSentAt = s_tick; s_cellSent = cell;
            return 1;
        }
    if (place == s_placeSent && room == s_placeSentRoom && out->run.cell == s_cellSent && s_curRun.run == s_runSent
        && s_tick - s_placeSentAt < 60) return 0;
    s_placeSent = place; s_placeSentRoom = room; s_placeSentAt = s_tick; s_cellSent = out->run.cell; s_runSent = s_curRun.run;
    /* host: the periodic message carries today's decisions in turn (late joiners get them) */
    today = RF4V(uint32_t, MON_RVA_g_calendarDailyRandomSeed);
    if (me_player() == 0)
        for (i = 0; i < RUNS; i++) {
            RunEnt *e = &s_runs[(s_runCursor + i) % RUNS];
            if ((e->r.flags & MRUN_CANON) && e->r.day_seed == today) {
                uint8_t cell = out->run.cell;
                out->run = e->r;
                out->run.cell = cell;
                s_runCursor = (s_runCursor + i + 1) % RUNS;
                break;
            }
        }
    return 1;
}

void monsters_on_place(int from, const uint8_t *msg, int len)
{
    const MsgPlace *m = (const MsgPlace *)msg;
    RunEnt *e;
    if (!s_ok || !msg || len < (int)sizeof *m || from < 0 || from >= MON_PLAYERS || from == me_player()) return;
    s_peerRun[from].mode = m->in_mode;
    s_peerRun[from].run = m->in_run;
    s_peerRun[from].rx = m->in_run ? (s_tick ? s_tick : 1) : 0;
    /* a cell the sender stands in, populated: the same cell of my copy of that floor is done too */
    if ((m->run.cell & 0x80) && CELL_DONE(m->run.cell & 0xF) && s_okMaze && maze_room(room_id()) && dung()
        && m->place && (m->place >> 8) == (place_now() >> 8) && (m->place & 0xFF) < DW_GRID_BYTES) {
        uint8_t *c = dung() + DW_GRID + (m->place & 0xFF), t = (uint8_t)(m->run.cell & 0xF);
        if (!CELL_DONE(*c & 0xF) && (*c & 0xF) != 3) {
            mp_log("monsters: maze cell %u populated by player %d: type %u -> %u", m->place & 0xFF, from, *c & 0xF, t);
            *c = (uint8_t)((*c & 0xF0) | t);
        }
    }
    if (!(m->run.flags & MRUN_VALID)) return;
    if (me_player() == 0) {
        /* host: the first record of a (day, area) wins; everyone hears the decision */
        e = run_find(m->run.day_seed, m->run.mode, m->run.run);
        if (e && (e->r.flags & MRUN_CANON)) {
            if (memcmp(&e->r.seed, &m->run.seed, 16)) {
                mp_log("monsters: player %d's maze run %u (area %u) differs from the decided one; it plays its own layout until it re-enters",
                       from, m->run.run, m->run.mode);
                e->sendPending = 1;
            }
            return;
        }
        e = run_slot(m->run.day_seed, m->run.mode, m->run.run);
        e->r = m->run;
        e->r.cell = 0;
        e->r.flags = MRUN_VALID | MRUN_CANON;
        e->sendPending = 1;
        mp_log("monsters: maze run %u of area %u decided by player %d's entry (seed %08X)", m->run.run, m->run.mode, from, m->run.seed);
    } else if (from == 0 && (m->run.flags & MRUN_CANON)) {
        e = run_slot(m->run.day_seed, m->run.mode, m->run.run);
        if ((e->r.flags & MRUN_VALID) && memcmp(&e->r.seed, &m->run.seed, 16))
            mp_log("monsters: the host decided maze run %u (area %u) differently; used from the next entry", m->run.run, m->run.mode);
        e->r = m->run;
        e->r.cell = 0;
        e->sendPending = 0;
    }
}

int monsters_boss_fight_state(void)
{
    int i, p;
    if (!s_ok || !s_okBoss || !mp_world_ready() || s_echo) return 0;
    /* Presence is authoritative while a new client is choosing its local boss variant. Check it even
     * before role resolution: a room entrant can briefly look like AUTH before adopting the stream. */
    for (p = 0; p < MON_PLAYERS; p++)
        if (p != me_player() && peer_on_room(p) && (s_peers[p].flags & MPF_BOSS)) return 1;
    /* A player who stayed here already cleared the room. Local story flags may offer the next variant
     * (Yokmir's Dead Tree after Ambrosia); it still belongs to that player's progression. */
    for (p = 0; p < MON_PLAYERS; p++)
        if (p != me_player() && peer_on_room(p) && (s_peers[p].flags & MPF_AUTH) && (s_peers[p].flags & MPF_BOSSDONE)) return 3;
    if (s_role == ROLE_AUTH) {
        /* A deferred entry scene can resume just after this PC adopts the previous authority's boss.
         * It must finish its room setup without spawning a second, locally-authoritative boss. */
        for (i = MON_BOSS_ID0; i < MON_IDS; i++)
            if (s_trk[i].actor && s_trk[i].adopted && !s_trk[i].gone && !s_trk[i].killSent) return 4;
        return 0;                                             /* otherwise this PC runs the place: it is first */
    }
    /* just entered, the role is not decided yet (about 20 frames): a boss intro that ran now ran in
     * full and then waited on a boss that became a mirror (the late player stood frozen, 2026-10-20) */
    if (s_role == ROLE_OFF && mp_others_present()) return -1;
    for (i = 0; i < MAX_MIR; i++)
        if (s_mir[i].actor && s_mir[i].boss && !s_mir[i].released && !s_mir[i].parked) return 1;
    for (i = 0; i < MON_IDS - MON_BOSS_ID0; i++) if (s_bossPend[i].have) return 1;
    if (s_bossKilledN) return 2;
    /* just arrived with other players on this map: their presence (every 15 ticks) is not in yet */
    if (mp_map_others() > 0 && s_settle < SETTLE_TICKS + 2 * PRESENCE_EVERY + 10) return -1;
    return 0;
}

/* noescape (noescape.c, "Disable Escape: Boss battles"): is a boss fight running in this PC's room? Unlike
 * monsters_boss_fight_state this also counts this PC's own bosses (it may be the authority) and only live
 * ones: boss_scan = the kill list (maze bosses) and the event actor list (event bosses), char 200..253 with
 * the boss-class flag 0x800, not gone, HP > 0; on a mirror the authority's boss (a live boss mirror, a
 * streamed boss not mirrored yet) or a peer on this room whose presence says MPF_BOSS. Game thread. */
int monsters_boss_active(void)
{
    uint8_t *b[8];
    int i, n, p;
    if (!s_ok || !field_ok()) return 0;
    n = boss_scan(b, 8);
    for (i = 0; i < n; i++) if (hp_of(b[i]) > 0) return 1;
    if (s_echo || !s_okBoss) return 0;
    for (i = 0; i < MAX_MIR; i++)
        if (s_mir[i].actor && s_mir[i].boss && !s_mir[i].released && !s_mir[i].parked) return 1;
    for (i = 0; i < MON_IDS - MON_BOSS_ID0; i++) if (s_bossPend[i].have) return 1;
    for (p = 0; p < MON_PLAYERS; p++)
        if (p != me_player() && peer_on_room(p) && (s_peers[p].flags & MPF_BOSS)) return 1;
    return 0;
}

int monsters_place_role(int *stream_from)
{
    int on = s_ok && !s_echo && mp_world_ready();
    if (stream_from) *stream_from = (on && s_role == ROLE_MIRROR) ? s_streamFrom : -1;
    return on ? s_role : ROLE_OFF;
}

/* monspawn.c, every tick on a mirror: a plain mirror of a scene's monster (MSF_EVENT) gives way to this
 * PC's own copy once one exists and no scene runs here (this player walked into the trigger after the
 * authority did), as an own boss takes a plain boss mirror's place in boss_mirror_tick */
void monsters_event_tick(void)
{
    int i;
    if (!s_ok || s_echo || s_role != ROLE_MIRROR || !field_ok() || mp_local_scene(1)) return;
    for (i = 0; i < MAX_MIR; i++) {
        Mir *m = &s_mir[i], *b;
        const MonState *ns;
        MonState st;
        uint8_t *own;
        uint32_t ep;
        if (!m->actor || m->boss || m->bound || m->released || m->parked || !(ns = mir_newest(m))) continue;
        if (!(ns->flags & MSF_EVENT) || (ns->flags & MSF_DYING) || !(own = event_candidate(ns))) continue;
        st = *ns;
        ep = m->epoch;
        mir_remove(m, "own copy of the scene monster appeared");
        if ((b = event_bind(&st, ep, own)) != NULL) {
            RingEnt *r = &b->ring[b->ringPos++ % RING];
            r->stamp = s_newest; r->have = 1; r->s = st; b->lastStamp = s_newest;
        }
    }
}

void monsters_want_place(void)
{
    uint8_t buf[sizeof(MonMsgHdr)];
    int to = s_streamFrom;
    if (!s_ok || s_echo || s_role != ROLE_MIRROR || to < 0 || to >= MON_PLAYERS || !field_ok()) return;
    if (s_wantAt && s_tick - s_wantAt < WANT_EVERY) return;
    /* v10: not from a menu (away, no scene): the place was handed over because of that pause and comes back
     * once this PC plays again (s_away clears after AWAY_OFF unpaused ticks); a scene still asks at once */
    if (!sf_want_send(s_away, mp_local_scene(0))) return;
    if (!s_wantAt) mp_log("monsters: this PC's scene has a fight on room %u that only this PC has: asking player %d for the room", room_id(), to);
    s_wantAt = s_tick ? s_tick : 1;
    fill_hdr((MonMsgHdr *)buf, MK_WANT, to, me_player());
    send_msg(buf, sizeof buf, 1, 0);
}

/* v11 (monspawn.c, the event-actor stream) */
int monsters_actor_shared(const void *actor)
{
    return s_ok && actor && (trk_any_of((const uint8_t *)actor) >= 0 || mir_by_actor((const uint8_t *)actor) != NULL);
}

int monsters_send_actors(const void *payload, int len, uint8_t count)
{
    uint8_t buf[1200];
    if (!s_ok || !mp_world_ready() || len < 0 || len > (int)sizeof buf - (int)sizeof(MonMsgHdr)) return 0;
    fill_hdr((MonMsgHdr *)buf, MK_EACTORS, MON_NOBODY, me_player());
    ((MonMsgHdr *)buf)->count = count;
    memcpy(buf + sizeof(MonMsgHdr), payload, len);
    send_msg(buf, (int)sizeof(MonMsgHdr) + len, 0, 0);
    return 1;
}

int monsters_echo(int32_t *dx)
{
    if (dx) *dx = s_echoDx;
    return s_ok && s_echo;
}

/* npcs.c: is player p on this PC's place now (its presence is fresh)? */
int monsters_peer_here(int p) { return s_ok && !s_echo && mp_world_ready() && p >= 0 && p < MON_PLAYERS && p != me_player() && peer_on_room(p); }

uint32_t monsters_place_key(void)
{
    return (s_ok && mp_world_ready()) ? place_now() : 0;
}

/* ================================================================ test keys (RF4MP_TEST_WARP / RF4MP_TEST_BOSS) */

/* Ctrl+F6: warp the player with the game's own hole-fall warp to RF4MP_TEST_WARP = "room,x,y[,area]"
 * (whole units; area >= 0 first runs Dungeon_BeginArea, so room 442 starts a fresh run of that
 * dungeon area). Ctrl+F5: spawn boss char RF4MP_TEST_BOSS 64 units right of the player into a free
 * kill-list slot (as ProcDungeon spawns maze bosses), to test boss sharing without its event. */
static void test_keys(void)
{
    static int keys, warpOk = -1, room, x, y, area = -1, bossChr;
    int f6 = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_F6) & 0x8000);
    int f5 = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_F5) & 0x8000);
    int f4 = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_F4) & 0x8000);
    int now = (f6 ? 1 : 0) | (f5 ? 2 : 0) | (f4 ? 4 : 0), pressed = now & ~keys;
    uint8_t *me = party(0);
    keys = now;
    if (warpOk < 0) {
        char v[64];
        warpOk = 0;
        if (GetEnvironmentVariableA("RF4MP_TEST_WARP", v, sizeof v) > 0) {
            char *p = v;
            room = strtol(p, &p, 10); if (*p == ',') p++;
            x = strtol(p, &p, 10);    if (*p == ',') p++;
            y = strtol(p, &p, 10);    if (*p == ',') { p++; area = strtol(p, &p, 10); }
            warpOk = room > 0;
        }
        if (GetEnvironmentVariableA("RF4MP_TEST_BOSS", v, sizeof v) > 0) bossChr = atoi(v);
        if (GetEnvironmentVariableA("RF4MP_TEST_BOSS_HP", v, sizeof v) > 0) s_testBossHp = atoi(v);
    }
    /* Ctrl+F4 (authority, bosses on): the first tracked live boss dies through the game's own boss
     * defeat (HP 0, Boss_BeginDefeatSequence through defeat_hook, which reports the KILL), killer = this
     * player. Every PC on the place then runs its own defeat sequence. */
    if ((pressed & 4) && s_okBoss && s_role == ROLE_AUTH && field_ok()) {
        int i;
        for (i = MON_BOSS_ID0; i < MON_IDS; i++) {
            Trk *t = &s_trk[i];
            uint8_t *a = t->actor, *st;
            if (!a || t->killSent || t->gone || actor_gone(a) || !(st = AT(uint8_t *, a, A_STATS))) continue;
            mp_log("monsters: test key: authority kills boss id %d (char %u)", i, t->chr);
            t->killer = (uint8_t)me_player();
            t->evFlags |= MEF_FORCED;
            AT(int32_t, st, S_HP) = 0;
            AT(uint32_t, st, S_STATUS) &= ~0x20u;
            memcpy(a + A_PREV, a + A_X, 8);
            memset(a + A_VEL, 0, 12);
            AT(int32_t, a, A_Z) = 0;
            AT(uint8_t *, a, A_LAST_ATTACKER) = party(0);
            defeat_hook(a);
            break;
        }
        if (i == MON_IDS) mp_log("monsters: test key: no tracked boss to kill");
    }
    if (!pressed || !field_ok() || !me || actor_paused(me)) return;
    if ((pressed & 1) && warpOk) {
        if (area >= 0) ((BeginAreaFn)RF4(MON_RVA_Dungeon_BeginArea))((int16_t)area);
        mp_log("monsters: test warp to room %d (%d, %d)%s", room, x, y, area >= 0 ? " as a dungeon entry" : "");
        ((HoleWarpFn)RF4(MON_RVA_Actor_BeginHoleFallWarp))(me, (int16_t)room, (int16_t)x, (int16_t)y, AT(uint16_t, me, A_FACING));
    }
    if ((pressed & 2) && boss_char((uint32_t)bossChr)) {
        uint8_t *gm = gate_mng(), *task, *a;
        int i;
        for (i = 0; gm && i < 10 && AT(uint8_t *, gm, GM_KILL + 8 * i); i++) {}
        if (!gm || i == 10) { mp_log("monsters: test boss: no free kill-list slot"); return; }
        task = (uint8_t *)((SpawnAtPosFn)RF4(MON_RVA_Actor_SpawnAtPos))(RF4V(void *, MON_RVA_g_gameMainTask), (uint16_t)bossChr, 0,
                                                                        AT(int32_t, me, A_X) + (64 << 12), AT(int32_t, me, A_Y));
        a = task ? AT(uint8_t *, task, T_WORK) : NULL;
        if (!a) { mp_log("monsters: test boss %d: spawn failed", bossChr); return; }
        if (AT(void *, a, A_STATS) && AT(int32_t, AT(uint8_t *, a, A_STATS), S_AI_SCRIPT) != -1) {
            void *args[4];
            args[0] = task; args[1] = a; args[2] = NULL; args[3] = (void *)(uintptr_t)1;   /* as ProcDungeon's descriptor */
            ((ScriptSpawnFn)RF4(MON_RVA_MonsterScript_SpawnTask))(args);
        }
        AT(uint8_t *, gm, GM_KILL + 8 * i) = a;
        AT(uint8_t, gm, GM_COUNT)++;
        if (s_testBossHp > 0 && AT(void *, a, A_STATS)) {
            /* RF4MP_TEST_BOSS_HP: a few hits kill it (and no spawn invulnerability without its event) */
            uint8_t *st = AT(uint8_t *, a, A_STATS);
            AT(int32_t, st, S_HP) = s_testBossHp < AT(int32_t, st, S_HP_MAX) ? s_testBossHp : AT(int32_t, st, S_HP_MAX);
            AT(uint32_t, st, S_STATUS) &= ~0x20u;
            AT(uint32_t, a, A_CONTROL) &= ~0x20u;
        }
        mp_log("monsters: test boss char %d spawned into kill-list slot %d (HP %d)", bossChr, i, hp_of(a));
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
    /* v3: maze floors (both generator calls wrapped, or neither: a half-wrapped run would diverge) */
    s_okMaze = !memcmp(RF4(s_sigMaze.rva), s_sigMaze.b, sizeof s_sigMaze.b);
    if (!s_okMaze) mp_log("monsters: %s at +%X has unexpected bytes; maze floors stay per PC", s_sigMaze.name, s_sigMaze.rva);
    else {
        const uint8_t *a = (const uint8_t *)RF4(MON_RVA_GenSite_Init), *b = (const uint8_t *)RF4(MON_RVA_GenSite_NextFloor);
        int okA = a[0] == 0xE8 && a + 5 + *(const int32_t *)(a + 1) == (const uint8_t *)RF4(MON_RVA_Dungeon_GenerateLayout);
        int okB = b[0] == 0xE8 && b + 5 + *(const int32_t *)(b + 1) == (const uint8_t *)RF4(MON_RVA_Dungeon_GenerateLayout);
        if (!okA || !okB || !hook_call(MON_RVA_GenSite_Init, MON_RVA_Dungeon_GenerateLayout, (void *)gen_init_hook)) {
            s_okMaze = 0;
            mp_log("monsters: maze generator call sites not as expected; maze floors stay per PC");
        } else if (!hook_call(MON_RVA_GenSite_NextFloor, MON_RVA_Dungeon_GenerateLayout, (void *)gen_floor_hook)) {
            /* the init wrapper stays installed (seed only); sharing is off */
            s_okMaze = 0;
            mp_log("monsters: next-floor generator call site not hooked; maze floors stay per PC");
        }
    }
    s_okBoss = !memcmp(RF4(s_sigBoss.rva), s_sigBoss.b, sizeof s_sigBoss.b);
    if (!s_okBoss) mp_log("monsters: %s at +%X has unexpected bytes; bosses stay per PC", s_sigBoss.name, s_sigBoss.rva);
    {   /* v4 */
        uint8_t ok4[sizeof s_sigV4 / sizeof s_sigV4[0]];
        for (i = 0; i < (int)(sizeof s_sigV4 / sizeof s_sigV4[0]); i++) {
            ok4[i] = !memcmp(RF4(s_sigV4[i].rva), s_sigV4[i].b, sizeof s_sigV4[i].b);
            if (!ok4[i]) mp_log("monsters: %s at +%X has unexpected bytes; its v4 feature is off", s_sigV4[i].name, s_sigV4[i].rva);
        }
        s_okDefeat = 0;
        if (s_okBoss && ok4[0]) {
            int h = hook_call(MON_RVA_DefeatSite_Dispatch, MON_RVA_Boss_BeginDefeatSequence, (void *)defeat_hook);
            h += hook_call(MON_RVA_DefeatSite_Knockdown, MON_RVA_Boss_BeginDefeatSequence, (void *)defeat_hook);
            s_okDefeat = h == 2;
            if (h == 1) mp_log("monsters: only one of the two boss defeat jumps wrapped; story and chain defeats partly per PC");
        }
        s_okGrab = ok4[1] && ok4[2];
        s_okThrow = s_okTame && ok4[9];
        s_okFx = hook_call(MON_SITE_Op43_Effect, MON_RVA_Effect_ApplyByKindAndSpawn, (void *)effect_hook);
        if (!s_okFx) mp_log("monsters: effect call site not hooked; mirrors show no projectiles");
        s_okVisFn[VISF_PHASE] = ok4[3] && ok4[8];
        s_okVisFn[VISF_BONES] = ok4[4];
        s_okVisFn[VISF_TINT] = ok4[5];
        s_okVisFn[VISF_FLY] = ok4[6];
        s_okVisFn[VISF_MOTION] = ok4[7];
    }
    {   /* v5 */
        int ok5[sizeof s_sigV5 / sizeof s_sigV5[0]];
        for (i = 0; i < (int)(sizeof s_sigV5 / sizeof s_sigV5[0]); i++) {
            ok5[i] = !memcmp(RF4(s_sigV5[i].rva), s_sigV5[i].b, sizeof s_sigV5[i].b);
            if (!ok5[i]) mp_log("monsters: %s at +%X has unexpected bytes; its v5 feature is off", s_sigV5[i].name, s_sigV5[i].rva);
        }
        s_okIcon = ok5[0] && ok5[1] && ok5[2] && ok5[3] && ok5[4] && ok5[5];
        s_okItem = s_okThrow && ok5[6] && ok5[7] && ok5[8] && ok5[9];
        /* v7: hand-fed items (only with the thrown path: same message and authority code) */
        s_okGive = s_okItem && hook_call(MON_RVA_GiveSite_UseItem, MON_RVA_Item_UseOnActor, (void *)give_use_hook);
        if (s_okItem && !s_okGive) mp_log("monsters: give-in-hand call site not hooked; a hand-fed item still acts on the mirror");
    }
    {   /* v8 */
        int ok8[sizeof s_sigV8 / sizeof s_sigV8[0]], all = 1, n = 0;
        for (i = 0; i < (int)(sizeof s_sigV8 / sizeof s_sigV8[0]); i++) {
            ok8[i] = !memcmp(RF4(s_sigV8[i].rva), s_sigV8[i].b, sizeof s_sigV8[i].b);
            if (!ok8[i]) mp_log("monsters: %s at +%X has unexpected bytes; its v8 feature is off", s_sigV8[i].name, s_sigV8[i].rva);
        }
        s_okEffGrab = ok8[0];
        for (i = 0; i <= 8; i++) all &= ok8[i];
        s_okHold = s_okGrab && all;
        s_okProcXp = ok8[5] && ok8[9] && hook_call(MON_RVA_ProcSite_ApplyDamage, MON_RVA_Combat_GetStatusProcMask, (void *)proc_mask_hook);
        s_okAct = hook_call(MON_RVA_Op42_ActionSite, MON_RVA_Action_TriggerAttacker, (void *)action_hook);
        /* the other effect call sites share op 43's thunk (one thunk, many E8s; patch_bytes checks each target) */
        if (s_okFx) {
            const uint8_t *s43 = (const uint8_t *)RF4(MON_SITE_Op43_Effect);
            const uint8_t *thunk = s43 + 5 + *(const int32_t *)(s43 + 1);
            for (i = 0; i < (int)(sizeof k_fxSites / sizeof k_fxSites[0]); i++) {
                uint8_t *site = (uint8_t *)RF4(k_fxSites[i]), expect[5], with[5];
                int32_t relOrig = (int32_t)((uint8_t *)RF4(MON_RVA_Effect_ApplyByKindAndSpawn) - (site + 5));
                int32_t relNew = (int32_t)(thunk - (site + 5));
                expect[0] = with[0] = 0xE8;
                memcpy(expect + 1, &relOrig, 4);
                memcpy(with + 1, &relNew, 4);
                n += patch_bytes(k_fxSites[i], expect, with, 5, "monster effect call");
            }
        }
        mp_log("monsters: v8 effect grabs %s, grab hold %s, status-skill XP %s, op 42 actions %s, %d/%d other effect sites",
               s_okEffGrab ? "on" : "off", s_okHold ? "on" : "off", s_okProcXp ? "on" : "off", s_okAct ? "on" : "off",
               n, (int)(sizeof k_fxSites / sizeof k_fxSites[0]));
    }
    s_okDoor = !memcmp(RF4(MON_RVA_KillAggregate_CountLiveTargets), k_sigCountLive, sizeof k_sigCountLive)
            && !memcmp(RF4(MON_RVA_KillAggregate_CountActiveExclude), k_sigCountKill, sizeof k_sigCountKill);
    if (!s_okDoor) mp_log("monsters: the KillAggregate counts (+%X, +%X) have unexpected bytes; a mirror's doors count only its own monsters",
                          MON_RVA_KillAggregate_CountLiveTargets, MON_RVA_KillAggregate_CountActiveExclude);
    s_okLeave = !memcmp(RF4(MON_RVA_Player_DeathTickCallback), k_sigDeathTick, sizeof k_sigDeathTick);
    if (!s_okLeave) mp_log("monsters: Player_DeathTickCallback at +%X has unexpected bytes; a fainted authority hands its room over only once its warp starts",
                           MON_RVA_Player_DeathTickCallback);
    s_okEmote = !memcmp(RF4(MON_RVA_Actor_ShowEmote), k_sigEmote, sizeof k_sigEmote);
    if (!s_okEmote) mp_log("monsters: Actor_ShowEmote at +%X has unexpected bytes; a fed mirror shows no tame reaction", MON_RVA_Actor_ShowEmote);
    s_okBa = 1;   /* bossaggro */
    for (i = 0; i < (int)(sizeof s_sigBa / sizeof s_sigBa[0]); i++)
        if (memcmp(RF4(s_sigBa[i].rva), s_sigBa[i].b, sizeof s_sigBa[i].b)) {
            mp_log("monsters: %s at +%X has unexpected bytes; bosses keep their own targets (threat split off)", s_sigBa[i].name, s_sigBa[i].rva);
            s_okBa = 0;
        }
    s_okForm = 1;
    for (i = 0; i < (int)(sizeof s_sigForm / sizeof s_sigForm[0]); i++)
        if (memcmp(RF4(s_sigForm[i].rva), s_sigForm[i].b, sizeof s_sigForm[i].b)) {
            mp_log("monsters: %s at +%X has unexpected bytes; mirrors keep their first form", s_sigForm[i].name, s_sigForm[i].rva);
            s_okForm = 0;
        }
    s_okWarp = 1;
    for (i = 0; i < (int)(sizeof s_sigWarp / sizeof s_sigWarp[0]); i++)
        if (memcmp(RF4(s_sigWarp[i].rva), s_sigWarp[i].b, sizeof s_sigWarp[i].b)) s_okWarp = 0;
    pvp_set_monster_hit_cb(mon_pair_cb);
    pvp_set_number_cb(number_cb);
    s_numFeed = pvp_ok;
    memset(s_trk, 0, sizeof s_trk);
    memset(s_mir, 0, sizeof s_mir);
    s_ok = 1;
    mp_log("monsters: installed v%d (state %u B, gate %u B; adoption %s, solid mirrors %s, taming %s, maze %s, bosses %s;"
           " defeat routing %s, grabs %s, thrown food %s, visuals %d%d%d%d%d; status icons %s, thrown items %s, hand-fed items %s)", MON_VER,
           (unsigned)sizeof(MonState), (unsigned)sizeof(MonGate), s_okAdopt ? "on" : "off", s_okPush ? "on" : "off",
           s_okTame ? "on" : "off", s_okMaze ? "on" : "off", s_okBoss ? "on" : "off", s_okDefeat ? "on" : "off",
           s_okGrab ? "on" : "off", s_okThrow ? "on" : "off", s_okVisFn[0], s_okVisFn[1], s_okVisFn[2], s_okVisFn[3], s_okVisFn[4],
           s_okIcon ? "on" : "off", s_okItem ? "on" : "off", s_okGive ? "on" : "off");
    return 1;
}

void monsters_tick(void)
{
    uint16_t room;
    uint32_t place;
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
    place = place_now();
    if (room != s_room || place != s_place) {
        /* the transition destroyed every actor of the old room; drop our links (destroy wrappers
         * already freed the mirror entries; mark any survivor). An authority says goodbye first, so
         * the players left on the old room adopt at once. */
        if (s_role == ROLE_AUTH && s_room && !s_echo) send_presence_room(s_room, s_place, 0);
        mir_remove_all(room != s_room ? "room changed" : "maze cell changed");
        trk_clear_all(0);
        hps_clear();
        lvs_clear();   /* lvlscale */
        memset(s_deadGen, 0, sizeof s_deadGen);
        memset(s_gateRec, 0, sizeof s_gateRec);
        s_streamFrom = -1;
        /* the new room's own request (Scene_FinalizeMajorTransition +0x140FA8 sets gate_mng +98 = the map id)
         * may be stashed already: gate_tick of the new map can run before this tick sees the room change.
         * Cleared with the old room's, the room had no gates on any PC until it was entered again (spawns
         * missing here and there in every dungeon, 2026-10-29). */
        if (room == s_room || s_stashSel != room) s_stashSel = 0;
        s_spawned = 0;
        s_settle = 0;
        s_echoAdoptAt = 0;
        if (s_hold.on) grab_hold_end(0);   /* v8: its grabber went with the room (the victim is let go) */
        s_inTameN = s_tameOkN = s_inItemN = 0;
        memset(s_bossPend, 0, sizeof s_bossPend);
        s_bossKilledN = s_bossDefeatedN = 0; s_bossDone = 0; s_bossStory = 0;
        s_placeStream = 0;
        s_wantAt = 0;
        s_doorHold = 0;
        set_role_raw(ROLE_OFF, room != s_room ? "room changed" : "maze cell changed");
        if (maze_room(room)) mp_log("monsters: maze place %08X (area %u, floor %u)", place, dung_mode(),
                                    dung() ? AT(uint16_t, dung(), DW_FLOOR) : 0);
        s_room = room;
        s_place = place;
    }
    fok = field_ok();
    if (fok) { s_settle++; s_blip = 0; }
    else if (++s_blip > BLIP_TICKS && s_role != ROLE_OFF) go_off("left the field");

    /* this PC's pause, debounced (menus, scenes) */
    if (party(0) && actor_paused(party(0))) { s_pausedTicks++; s_unpausedTicks = 0; if (s_pausedTicks >= AWAY_ON) s_away = 1; }
    else { s_unpausedTicks++; if (s_unpausedTicks >= AWAY_OFF) { s_away = 0; s_pausedTicks = 0; } }

    puppets_update();
    if (s_echo) echo_keys();

    if (maze_room(room) && !s_okMaze) { if (s_role != ROLE_OFF) go_off("procedural dungeon floor (maze sharing off)"); }
    else if (fok) role_tick();
    /* maze: hold the cell's countdown until this PC simulates it or the authority's stream is here */
    s_mazeHold = maze_room(room) && s_okMaze && !s_echo
              && (s_role == ROLE_OFF || (s_role == ROLE_MIRROR && !s_placeStream));
    if (fok && s_role == ROLE_MIRROR && maze_room(room)) maze_cell_sync();
    if (fok && (s_role == ROLE_MIRROR || s_echo)) { fx_tick(); num_tick(); } else s_fxN = s_numN = 0;
    if (fok) tame_reaction_tick();
    hps_options_tick();
    if (fok) hps_party_tick();   /* hpscale: a scaled monster tamed here gets its own HP back */
    lvs_options_tick();
    if (fok) lvs_party_tick();   /* lvlscale: and its natural level */
    if (s_role == ROLE_AUTH && s_settle >= SETTLE_TICKS) {
        rearm_spawner();
        /* In the maze, +98 is rearmed before the game's countdown branch actually populates the
         * cell. Advertising SPAWNED in that gap lets a simultaneous successor discard its request. */
        if (!maze_room(room) || (cur_cell() && CELL_DONE(*cur_cell() & 0xF))) s_spawned = 1;
    }

    /* presence: every PRESENCE_EVERY ticks and on a change (also while paused or fading: the others
     * must not take the room from a player whose world is merely stopped) */
    if (!s_echo && (!maze_room(room) || s_okMaze)) {
        uint8_t f = presence_flags(), bz = (uint8_t)((f & MPF_AUTH) && room_busy() != 0);
        /* v9: also when the room becomes clear or not clear (the mirrors' doors wait for it) */
        if (f != s_lastPresFlags || bz != s_lastBusyNz || s_tick % PRESENCE_EVERY == 0) {
            send_presence_room(room, place, f);
            s_lastPresFlags = f;
            s_lastBusyNz = bz;
        }
    }
    if (s_okWarp) test_keys();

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
        grab_scan();
        trk_near_puppets();
        ba_sample();   /* bossaggro: this PC's own hits of the last tick chain */
        run_queue(s_inHit, &s_inHitHead, &s_inHitN, apply_player_hit, 1);
        ba_tick();     /* bossaggro: the forwarded hits, then the target rolls */
        run_tames();
        run_items();
        if (mp_map_others() > 0 || s_echo) {
            if (s_tick % SEND_EVERY == 0) capture_and_send(0);
            if (s_tick % GATES_EVERY == 0) capture_gates(0);
            if (s_tick % VIS_EVERY == 1) capture_vis();
        }
        register_hurt_volumes();
    } else {
        s_inHitN = 0;
        s_inTameN = 0;
        s_inItemN = 0;
    }
    if (!fok) {
    } else if (s_role == ROLE_MIRROR || s_echo) {
        mirrors_tick();
        run_queue(s_inAtk, &s_inAtkHead, &s_inAtkN, apply_monster_attack, 0);
        grab_hold_tick();
        if (s_tameOkN) finish_tames();
        register_mirror_bodies();
        /* v8: the puppets' ch0 volumes here too (homing replays aim at the same players; auth_puppet_hit) */
        if (s_okFx && !s_echo) register_hurt_volumes();
        door_tick();
    } else {
        if (s_doorHold) door_tick();             /* (logs the end of the wait) */
        if (s_hold.on) grab_hold_end(0);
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
    if (s_ok && s_role == ROLE_AUTH && s_room && !s_echo) send_presence_room(s_room, s_place, 0);   /* goodbye */
    for (i = 0; i < MAX_MIR; i++) if (s_mir[i].actor) s_mir[i].released = 1;
    for (i = 0; i < MON_IDS; i++) { s_trk[i].actor = NULL; s_trk[i].killSent = 0; s_trk[i].gone = 0; }
    /* s_bwrap stays: the teardown still runs the wrapped bosses' destroys, which need their originals */
    memset(s_pup, 0, sizeof s_pup);
    memset(s_hurtOf, 0, sizeof s_hurtOf);
    memset(s_bossDropRules, 0, sizeof s_bossDropRules);
    s_bossDropOverflowLogged = 0;
    s_hold.on = 0;            /* v8: the victim goes with the world (nothing touched) */
    memset(s_gateRec, 0, sizeof s_gateRec);
    s_role = ROLE_OFF;
    s_streamFrom = -1;
    s_stashSel = 0;
    s_settle = 0;
    s_room = 0;
    s_place = 0;
    s_spawned = 0;
    s_echoAdoptAt = 0;
    s_mazeHold = 0;
    s_placeStream = 0;
    memset(s_bossPend, 0, sizeof s_bossPend);
    s_bossKilledN = s_bossDefeatedN = 0; s_bossDone = 0;
    s_inHitN = s_inAtkN = s_outN = s_inTameN = s_tameOkN = s_inItemN = 0;
    s_fxN = s_numN = 0;
    hps_clear();
    lvs_clear();   /* lvlscale */
    tame_reaction_reset();
    monspawn_world_unloading();   /* v11: the event-actor copies go with the world */
}

void monsters_forget_player(int player)
{
    int i;
    if (player >= 0 && player < MON_PLAYERS) {
        memset(&s_peers[player], 0, sizeof s_peers[player]);
        memset(&s_peerRun[player], 0, sizeof s_peerRun[player]);
    }
    if (player == s_streamFrom) { s_lastRx = s_tick - PEER_FRESH; s_roleSince = s_tick - SUCCESSION_GRACE; }   /* adopt now */
    for (i = 0; i < IN_Q; i++) if (s_inHit[i].from == player) s_inHit[i].h.version = 0;   /* dropped when applied */
    monspawn_forget_player(player);   /* v11: that player's event-actor copies go */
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
