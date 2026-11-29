/* companions.c: the other players' companions and mounts shown on this PC ("companion puppets").
 *
 * Sender: every COMP_SEND_EVERY frames companions_capture() packs g_playerActor[1..2] and, while the
 * local player rides a monster that is in neither slot, that mount (player +0x108).
 *
 * Receiver: each streamed actor becomes an actor made by the game's own Actor_SpawnAtPos
 * (+0x15A4E0): char ids < 48 go through Npc_BuildCharNpcActorTask (+0x15B340, a bare "char_npc":
 * no NPC record, no schedule, no AI script), monsters through Actor_SpawnByCharId (+0x15B510, a bare
 * "char_monster", farm slot -1, no AI script). Neither registers the actor anywhere (party arrays,
 * NPC record +0x40, kill list, companion gauge): only Companion_FinalizeInPartyAllocStatsAndGauge
 * (+0x15AB70) does that and it is never called. Then:
 *   - status +0x10: clear 0x2 (NPC class), 0x4 (wild), 0x200 (party). Without 0x2 and with farm slot
 *     +486 = -1, Save_SerializePlayerEquipment (+0xAE750, run by Actor_DestroyAndFreeResources and
 *     Task_MarkForDestruction) writes nothing (it would otherwise copy a villager puppet's record over
 *     g_saveBuffer_npcsBlock[char]); and Actor_PreTickFrameCleanupAndDecay's trigger-zone code
 *     ((status & 0x2A) == 0xA) never fires map events for it.
 *   - control +0x238 |= 0xC0: never culled or destroyed by the camera-range test.
 *   - task hooks: state tick = empty (no AI, no Npc_FinalizeTeleportAndNotify), post-tick =
 *     Actor_SyncSceneNodeTransformAndAnim only (no physics, no HitTask registration: no push, no
 *     damage, no talk/interact), destroy = wrapper (forget the entry, unseat a rider, release clip
 *     refs, then the original); cb_anim_end = empty.
 *   - position, facing, model and clip written from the stream every tick (as puppet.c).
 * Knocked out (v2): a companion at HP 0 lies in the game's own KO pose (Actor_BeginFaintOrDeathSequence
 * +0xA71E0: state 9, clip anim base +8; Actor_TickKnockedIntoAirAndLand +0xA77C0: 10 / +9 and 11 / +10;
 * a party actor at HP 0 then stays in Actor_TickKnockdownRecover +0xA7BF0 at state 11 until healed, and
 * gets up with 12 / +11). Those are the streamed clip and action state, so the puppet lies and gets up
 * with it; CSF_KO only reports it (log).
 * Emotes (v2): the speech-bubble icon (+320) of the sender's companion is streamed with a show counter
 * and replayed on the puppet with the game's Actor_ShowEmote (+0xA52E0), as emotes.c does for players.
 * Status icons and HP (v3): the sender's +0xB4 status conditions are drawn over the puppet as
 * Actor_TickStatusConditionDamageAndIcon (+0xA5440) draws them (only the drawing: no poison, no faint);
 * its HP fraction goes to hud.cpp (companions_hp).
 * Sounds (v3): what the sender's companion plays through its attack timeline (op 45,
 * AnimEvent_Op45_PlaySfxAtActor +0xACCB0, its g_animEventOpHandlerTable entry is replaced) and through the
 * four villager voice functions (their Sfx_PlayAtWorldPos calls, attributed by the position they pass) is
 * streamed as sound ids and played with Sfx_PlayAtWorldPos at the puppet.
 * Effects (v4): what a party-slot companion casts through its attack timeline (op 43,
 * AnimEvent_Op43_TriggerEffectKind +0xAC940, its g_animEventOpHandlerTable entry is replaced) is streamed as
 * (kind, level, facings, RNG) and cast again on the puppet with Effect_ApplyByKindAndSpawn (+0xECEC0), as
 * monsters.c replays a monster's projectiles on its mirrors. Visual only: companions_pair_filter, called
 * first by pvp.c's pair handler, rejects every hit volume owned in a companion puppet's task subtree, and
 * the kinds that act on other actors without hit volumes are never replayed (fx_replayable).
 * Player effects (v5): the same message carries what this PC's PLAYER starts through its attack timeline
 * (op 43 effect casts: spells, staff shots, rune abilities; op 42 actions: weapon-skill, charge and ex-move
 * visuals). The receiver casts them on that player's puppet (puppet.c) when the puppet's playback reaches
 * the cast, at the cast's position and facings with the sender's RNG, visual only (companions_pair_filter
 * covers the puppet body's subtree too; the healing spells are rebuilt from their caster-side visuals).
 * The pure rules are in spellfx.h.
 * Healing other players (partyheal): when this PC's player or a party companion casts Cure, Cure All or a Medi
 * spell, every other player (and its party companions) whose puppet the spell reaches here gets one PartyHeal
 * (the HP change computed with the game's own formula for a party member, the kind and level); that player's
 * PC applies it to its own actors with the game's dispatch slot and Actor_DecrementHP (heal_send / heal_run).
 * companions_install() checks the first bytes of every function used. */
#include <windows.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>
#include "rf4s.h"
#include "patch.h"
#include "puppet.h"
#include "bodysfx.h"   /* the player's own timeline sounds go out with its state */
#include "companions.h"
#include "charmodel.h"
#include "spellfx.h"
#include "pvp.h"
#include "netguard.h"   /* secgame: checks on received values (DESIGN.md section 21.2) */

/* ---------------------------------------------------------------- RF4S.exe RVAs */
#define CMP_RVA_g_playerActor            0xE15078  /* Actor_t*[3]: 0 player, 1..2 companions (index 2 = g_companion2Actor) */
#define CMP_RVA_g_gameMainTask           0xE12878
#define CMP_RVA_g_currentMapTask         0xE15188
#define CMP_RVA_g_currentScene           0xE98FA8
#define CMP_RVA_g_globalGameStateFlags   0xE94F6C
#define CMP_RVA_g_currentRoomId          0x9EC578
#define CMP_RVA_g_npcRecordTable         0xE9C490  /* g_gameGlobalsSlotTable.entries: -> NpcRecord*[48]; record +0x40 = its Actor_t* (on this map) */
#define CMP_RVA_g_farmMonsterMng         0xE9ABE0  /* -> mng: +256 11 x slot work* (slot +0 Actor_t*, +21 record index) */
#define CMP_RVA_g_MonsterFarmTable       0xE98FB0  /* 200 x 36 B: +21 u8 home room, +22 u16 current room, +26/+28 x/y, +32 u32 flags */

#define CMP_RVA_Actor_SpawnAtPos                    0x15A4E0  /* (parent, char, mode, x_q12, y_q12) -> Task_t* */
#define CMP_RVA_Npc_BuildCharNpcActorTask           0x15B340  /* called by it for char < 48 (checked, not called) */
#define CMP_RVA_Actor_SpawnByCharId                 0x15B510  /* called by it for monsters (checked, not called) */
#define CMP_RVA_Actor_PreTickFrameCleanupAndDecay   0x9FC90   /* default actor pre-tick (stored) */
#define CMP_RVA_Actor_SyncSceneNodeTransformAndAnim 0xA0F60   /* (actor) */
#define CMP_RVA_Actor_ApplyAnimArchiveToWidget      0x1B6390  /* (model, archive) */
#define CMP_RVA_nsFileArchive_Load                  0x241A50  /* (index, 0x40, -, -) */
#define CMP_RVA_nsFileArchive_Release               0x241B80  /* (index, 0) */
#define CMP_RVA_Resource_AttachToTask               0x9F100   /* (actor, file index, 1) */
#define CMP_RVA_Actor_EquipStartingItemByNpcParam   0xD4630   /* (actor, item, 0.0f, NULL, 0.0f) */
#define CMP_RVA_Actor_DestroyAndFreeResources       0x9EDC0   /* Actor_AllocTask's default task +0x50 */
#define CMP_RVA_Actor_ShowEmote                     0xA52E0   /* (actor, icon): misnamed Npc_StopAnimAndClearOutfitOverride */
/* v3: status icon (the drawing half of Actor_TickStatusConditionDamageAndIcon +0xA5440, as monsters.c's status_icon) */
#define CMP_RVA_Sprite_SpawnFromItemId              0x2441E0  /* (parent task, u32 args[5], kind) -> widget */
#define CMP_RVA_Widget_SetPosition                  0x2448F0  /* (widget, x, y) */
#define CMP_RVA_Game_IsPlayerCameraTickActive       0x9CDD0   /* () -> u16 */
#define CMP_RVA_StatusIcon_SpawnArgs                0xA54B5   /* mov [rsp+40h], 8C6h: the icon sheet id 2246 */
#define CMP_RVA_Actor_IsKnockoutPose                0xA6BB0   /* Actor_IsKnockoutPoseOrAnimId13Or25(actor) -> u16 */
#define CMP_RVA_g_sinCosTableQ12                    0x4D5950  /* i16 table: the icon's bob */
/* v3: sounds */
#define CMP_RVA_Sfx_PlayAtWorldPos                  0xA4770   /* (id, x_q12, y_q12, volume) */
#define CMP_RVA_AnimEvent_Op45                      0xACCB0   /* AnimEvent_Op45_PlaySfxAtActor(anim task): Sfx_PlayAtWorldPos(op +4, actor x, y, 1.0) */
#define CMP_RVA_AnimEventOp45Entry                  0x4BB958  /* g_animEventOpHandlerTable (+0x4BB7F0, .rdata, dispatched by
                                                                 Actor_PreTickFrameCleanupAndDecay at +0xA02F3) entry 45 */
/* v4: effects */
#define CMP_RVA_AnimEvent_Op43                      0xAC940   /* AnimEvent_Op43_TriggerEffectKind(anim task): Effect_ApplyByKindAndSpawn
                                                                 (actor task, kind, level) at +0xACC14 (monsters.c redirects that call) */
#define CMP_RVA_AnimEventOp43Entry                  0x4BB948  /* g_animEventOpHandlerTable entry 43 */
#define CMP_RVA_Effect_ApplyByKindAndSpawn          0xECEC0   /* (caster task, kind, level): gates, then g_currentEffectLevel / Kind, then
                                                                 g_effectKindSpawnTable (+0x4CE330, 452 entries) [kind](task, actor) */
#define CMP_RVA_g_currentEffectKind                 0xE956AC  /* u16, written at +0xED1D7 just before the kind dispatch */
#define CMP_RVA_g_currentEffectLevel                0xE956A8  /* i16, written at +0xED1CD */
#define CMP_RVA_g_mmixRandomState                   0xE980A8  /* u64 */
#define CMP_RVA_PairCallSite                        0x2440BC  /* Hit_InvokePairHandlersAndRecordRecentHitId's +0x98 call: pvp.c's patch */
#define CMP_EFFECT_KINDS                            SFX_EFFECT_KINDS   /* g_effectKindSpawnTable entries (kind 452 is past its end) */
/* v5: the player's own effects */
#define CMP_RVA_AnimEvent_Op42                      0xAC8B0   /* AnimEvent_Op42_TriggerActionAtActorPos(anim task): Action_TriggerAttacker(actor
                                                                 task, op +4, {x, y, depth, +20 |= 1}) at +0xAC90D (monsters.c redirects that call) */
#define CMP_RVA_AnimEventOp42Entry                  0x4BB940  /* g_animEventOpHandlerTable entry 42 */
#define CMP_RVA_g_effectKindSpawnTable              0x4CE330  /* void (*)(task, actor) [452]: what Effect_ApplyByKindAndSpawn calls at the end */
#define CMP_RVA_MagicEffect_TriggerByDispatchIndex  0xED210   /* (parent task, slot, payload): a "magic" child actor, then
                                                                 g_magicEffectSpawnDispatchTable (+0x4CDBA0)[slot] */
#define CMP_RVA_Action_TriggerAttacker              0xB55B0   /* (parent task, action id, payload[112]) */
#define CMP_RVA_Kind0Handler                        0xED750   /* g_effectKindSpawnTable[0]: Effect_Sfx1002255_TriggerDisp0 (table check) */
#define CMP_RVA_Kind46Handler                       0xF0A40   /* [46]: Combat_BroadcastAlertNearbyHostilesAndCompanions (Cure) */
#define CMP_RVA_Kind47Handler                       0xF0D80   /* [47]: Combat_BroadcastAlertToAllHostilesAndCompanions (Cure All) */
#define CMP_RVA_Kind50Handler                       0xF1240   /* [50]: Combat_BroadcastAlertActionFToAllHostilesAndPerCompanionSfx (Medi*) */
/* v4: boss companions (char 200..253): the two global side effects of Actor_SpawnByCharId's boss branch, undone */
/* partyheal: healing other players (spellfx.h "healing other players") */
#define CMP_RVA_nsFileArchive_GetData               0x241D70  /* (index) -> the loaded file's data, NULL while it streams */
#define CMP_ARC_rf3ParamMagic                       14817     /* 0x39E1, read by EffectTask_BindDescriptorAndApply +0xED5D9 */
#define CMP_RVA_g_effectLevelDamageTable            0x4BB7B0  /* i16[11], indexed by g_currentEffectLevel (+0xED6DE) */
#define CMP_RVA_Actor_DecrementHP                   0xB1C60   /* (actor, amount): negative heals, clamped to hp_max */
#define CMP_RVA_DamageNumber_SpawnWithStyle         0xB5790   /* (actor, value, x, y, crit): value < 0 = heal style 2 */
#define CMP_RVA_Player_DeathTickCallback            0x17A440  /* a fainted player's task tick: a target in it gets no heal */
#define CMP_RVA_g_currentBossState                  0xE95CF0  /* -> the maze's "dung" work: +200 = boss BGM id playing (0 = none) */
#define CMP_RVA_g_currentPlayerTaskForCamera        0xE12D68  /* Task_t*: work +40 / +48 = the kill aggregate's attacker slots */
#define CMP_RVA_BossBgmTest                         0x15B63A  /* in it: test rdx,rdx; jz; cmp [rdx+0C8h], r12d (r12d = 0); jnz = no switch */
#define CMP_RVA_BossKillAggregateCall               0x15C372  /* test [rdi+10h],800h; jz; cmp [rdi+8],0EDh; jz; mov rcx,rdi; call KillAggregate_SetOrClearAttacker */
/* the Sfx_PlayAtWorldPos call of each villager voice function (actor +0x58 / +0x5C passed as the position) */
static const uint32_t k_voiceSites[] = {
    0x15D1B4,   /* Actor_PlayExertionGrunt (voice slots 28/29) */
    0x15D22B,   /* Npc_PlayVoiceCategory30_AtWorldPos (+0x15D1D0): attack / skill voice */
    0x15D27D,   /* Npc_PlayVoiceCategory31_AtWorldPos (+0x15D240), tail jump: hit / item reaction voice */
    0x15D2E5,   /* Npc_PlayGenericLandingGrunt (+0x15D2A0), tail jump */
};

static const struct { uint32_t rva; uint8_t n; uint8_t b[16]; const char *name; } s_sig[] = {
    { CMP_RVA_Actor_SpawnAtPos,                    12, {0x40,0x55,0x57,0x48,0x83,0xEC,0x58,0x48,0x89,0x74,0x24,0x78}, "Actor_SpawnAtPos" },
    { CMP_RVA_Npc_BuildCharNpcActorTask,           16, {0x48,0x89,0x6C,0x24,0x10,0x48,0x89,0x74,0x24,0x18,0x57,0x48,0x83,0xEC,0x30,0x0F}, "Npc_BuildCharNpcActorTask" },
    { CMP_RVA_Actor_SpawnByCharId,                 16, {0x48,0x89,0x5C,0x24,0x20,0x55,0x56,0x41,0x54,0x41,0x56,0x41,0x57,0x48,0x81,0xEC}, "Actor_SpawnByCharId" },
    { CMP_RVA_Actor_PreTickFrameCleanupAndDecay,   16, {0x48,0x89,0x5C,0x24,0x18,0x48,0x89,0x74,0x24,0x20,0x57,0x48,0x83,0xEC,0x40,0x48}, "Actor_PreTickFrameCleanupAndDecay" },
    { CMP_RVA_Actor_SyncSceneNodeTransformAndAnim, 16, {0x40,0x55,0x56,0x57,0x48,0x8D,0x6C,0x24,0xE0,0x48,0x81,0xEC,0x20,0x01,0x00,0x00}, "Actor_SyncSceneNodeTransformAndAnim" },
    { CMP_RVA_Actor_ApplyAnimArchiveToWidget,      10, {0x48,0x85,0xC9,0x0F,0x84,0x6B,0x03,0x00,0x00,0x55}, "Actor_ApplyAnimArchiveToWidget" },
    { CMP_RVA_nsFileArchive_Load,                  10, {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x6C,0x24,0x10}, "nsFileArchive_Load" },
    { CMP_RVA_nsFileArchive_Release,               10, {0x40,0x53,0x57,0x41,0x56,0x48,0x83,0xEC,0x40,0x48}, "nsFileArchive_Release" },
    { CMP_RVA_Resource_AttachToTask,               16, {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x74,0x24,0x10,0x57,0x48,0x83,0xEC,0x30,0x41}, "Resource_AttachToTask" },
    { CMP_RVA_Actor_EquipStartingItemByNpcParam,   16, {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x6C,0x24,0x10,0x48,0x89,0x74,0x24,0x18,0x57}, "Actor_EquipStartingItemByNpcParam" },
    { CMP_RVA_Actor_DestroyAndFreeResources,       16, {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x6C,0x24,0x10,0x48,0x89,0x74,0x24,0x18,0x57}, "Actor_DestroyAndFreeResources" },
};
/* checked on its own: a mismatch only turns companion emotes off */
static const uint8_t s_sigEmote[12] = {0x48,0x89,0x5C,0x24,0x10,0x57,0x48,0x81,0xEC,0xB0,0x00,0x00};
/* v3, checked on their own: a mismatch turns only the status icon / the sounds off */
static const struct { uint32_t rva; uint8_t b[10]; const char *name; } s_sigIcon[] = {
    { CMP_RVA_Sprite_SpawnFromItemId,        {0x48,0x89,0x74,0x24,0x10,0x57,0x48,0x83,0xEC,0x20}, "Sprite_SpawnFromItemId" },
    { CMP_RVA_Widget_SetPosition,            {0x48,0x85,0xC9,0x74,0x64,0x39,0x51,0x18,0x74,0x2C}, "Widget_SetPosition" },
    { CMP_RVA_Game_IsPlayerCameraTickActive, {0xF7,0x05,0x92,0x81,0xDF,0x00,0x00,0x10,0x00,0x00}, "Game_IsPlayerCameraTickActive" },
    { CMP_RVA_StatusIcon_SpawnArgs,          {0xC7,0x44,0x24,0x40,0xC6,0x08,0x00,0x00,0xF3,0x0F}, "Actor_TickStatusConditionDamageAndIcon icon id" },
    { CMP_RVA_Actor_IsKnockoutPose,          {0x48,0x8B,0x01,0x48,0x8D,0x15,0xD6,0x30,0x00,0x00}, "Actor_IsKnockoutPoseOrAnimId13Or25" },
};
static const uint8_t s_sigSfx[10]  = {0x48,0x89,0x5C,0x24,0x10,0x48,0x89,0x6C,0x24,0x18};   /* Sfx_PlayAtWorldPos */
static const uint8_t s_sigOp45[12] = {0x48,0x83,0xEC,0x28,0x48,0x8B,0x51,0x20,0x48,0x85,0xD2,0x74};   /* AnimEvent_Op45 */
/* v4, checked on their own: a mismatch turns only the effects off */
static const uint8_t s_sigOp43[12]  = {0x48,0x89,0x5C,0x24,0x08,0x57,0x48,0x83,0xEC,0x20,0x48,0x8B};  /* AnimEvent_Op43 */
static const uint8_t s_sigEffect[12] = {0x66,0x44,0x89,0x44,0x24,0x18,0x53,0x55,0x41,0x55,0x48,0x83}; /* Effect_ApplyByKindAndSpawn */
static const uint8_t s_pvpPairPatch[7] = {0x48,0x8B,0xCB,0x48,0x8B,0xD7,0xE8};   /* mov rcx,rbx; mov rdx,rdi; call (pvp.c) */
/* v5, checked on their own: a mismatch turns only the player effects off (sending or replaying) */
static const uint8_t s_sigOp42[13]    = {0x48,0x89,0x5C,0x24,0x10,0x57,0x48,0x81,0xEC,0xA0,0x00,0x00,0x00};  /* AnimEvent_Op42 */
static const uint8_t s_sigDispatch[12] = {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x74,0x24,0x10,0x57,0x48}; /* MagicEffect_TriggerByDispatchIndex */
static const uint8_t s_sigTrigger[10] = {0x48,0x89,0x6C,0x24,0x10,0x48,0x89,0x74,0x24,0x20};           /* Action_TriggerAttacker */
static const uint8_t s_sigGetData[13] = {0x48,0x89,0x5C,0x24,0x08,0x57,0x48,0x83,0xEC,0x20,0x48,0x8B,0x1D}; /* nsFileArchive_GetData */
static const uint8_t s_sigDecHp[10]   = {0x48,0x8B,0x81,0x30,0x01,0x00,0x00,0x48,0x85,0xC0};           /* Actor_DecrementHP */
static const uint8_t s_sigNumStyle[10] = {0x48,0x83,0xEC,0x48,0x45,0x33,0xD2,0x4C,0x8B,0xD9};          /* DamageNumber_SpawnWithStyle */
/* v4, boss companions: a mismatch keeps bosses out */
static const uint8_t s_sigBossBgm[16] = {0x48,0x85,0xD2,0x0F,0x84,0xDA,0x00,0x00,0x00,0x44,0x39,0xA2,0xC8,0x00,0x00,0x00};
static const uint8_t s_sigBossAggr[26] = {0xF7,0x47,0x10,0x00,0x08,0x00,0x00,0x74,0x11,0x81,0x7F,0x08,0xED,0x00,0x00,0x00,0x74,0x08,
                                          0x48,0x8B,0xCF,0xE8,0x44,0x09,0xF4,0xFF};

/* ---------------------------------------------------------------- struct offsets */
#define T_POOL         0x18       /* Task_t: its pool (+112 / +116 nonzero = paused) */
#define T_FLAGS        0x20       /* Task_t: 0x100 kill */
#define T_PRE_TICK     0x30
#define T_TICK         0x38       /* must stay non-NULL or the scheduler skips pre/post too */
#define T_POST_TICK    0x40
#define T_DESTROY      0x50
#define T_WORK         0xB0
#define T_FIRST_CHILD  0x60
#define T_CHILD_NEXT   0x70
#define PFX_ROOTS      32
#define PFX_ROOT_CHILDREN 128
#define PFX_HOOKS      128
#define TF_KILL        0x100u

#define A_TASK         0x000
#define A_CHAR         0x008
#define A_STATUS       0x010      /* 0x1 player, 0x2 NPC, 0x4 wild monster, 0x200 party, 0x4000 rides, 0x8000 is ridden */
#define A_NODE         0x018
#define A_MODEL        0x020
#define A_CB_ANIM_END  0x048
#define A_Z            0x050
#define A_X            0x058
#define A_Y            0x05C
#define A_DEPTH        0x060
#define A_PREV         0x064
#define A_VEL          0x070
#define A_SCALE        0x088
#define A_FACING       0x09C
#define A_FACING2      0x09E      /* Actor_TickHeldByCarrier copies both from the rider */
#define A_MODEL_YAW    0x0A2
#define A_HEAD_H       0x0AC      /* u16 head height (the status icon sits above it) */
#define A_AILMENTS     0x0B4      /* u32 +180: status conditions 0x01 poison .. 0x40 faint */
#define A_TILE_X       0x0CC      /* also added to the status icon's screen x / y (+0xA576E / +0xA579B) */
#define A_TILE_Y       0x0D0
#define A_HELD         0x108      /* rider: the mount */
#define T_PARENT       0x58       /* Task_t: parent task */
#define A_STATS        0x130      /* stats +0 = HP (i32) */
#define A_SKILLS       0x138      /* SkillSlot_t[] (8 bytes each, +0 level): the healing formula reads [12] */
#define S_HP_MAX       0x08       /* stats +8 hp_max (u32) */
#define S_INT          0x14       /* stats +0x14 int_base */
#define S_MAT          0x24       /* stats +0x24 mat_total */
#define A_INNER        0x1A8      /* players: ActorInner_t* (+1832 u16 action flags) */
#define I_ACTION_WORD  1832       /* the light spells' slots 1 / 2 OR 0x800 into a player caster's (put back on a puppet) */
#define A_EMOTE        0x140      /* u32 +320: speech-bubble icon (Actor_ShowEmote); stays set after a one-shot bubble ends */
#define A_ICON         0x150      /* +336 SpriteWidget_t*: the status-condition icon (NULL = none) */
#define A_ICON_LIFT    0x20C      /* i32: subtracted from the status icon's screen y */
#define A_ICON_HOLD    0x234      /* bits 8..9: frames the status icon stays hidden (counted down by its tick) */
#define A_ACTION_STATE 0x1CC
#define A_ANIM_ID      0x1D0
#define A_MODEL_RES    0x1D8
#define A_FARM_SLOT    0x1E6      /* i16 +486: farm-monster save slot, -1 = none (Save_SerializePlayerEquipment) */
#define A_OUTFIT       0x1E8
#define A_MODEL_BASE   0x220
#define A_ANIM_BASE    0x222
#define A_CONTROL      0x238      /* 0x40 skip range cull, 0x80 never culled, 0x40000000 dying */
#define A_MISC         0x23C      /* 0x4 culled this frame */
#define A_SIGNAL_SLOT  0x250

#define SF_NPC         0x2u
#define SF_WILD        0x4u
#define SF_PARTY       0x200u
#define SF_RIDING      0x4000u
#define SF_PLAYER      0x1u
#define SF_RIDDEN      0x8000u    /* Effect_ApplyByKindAndSpawn pays RP / gives XP to a ridden caster's +264 rider */
#define HV_OWNER       0x90       /* hit volume: owner actor */
#define SF_NOT_MONSTER 0x111u     /* player, item, projectile: never a "field monster" target */

#define N_FLAGS        0x008
#define W_NODE         0x08       /* SpriteWidget_t */
#define W_FRAME        0x14       /* u32 requested frame: the status icon's condition index 0..6 */
#define W_DEPTH        0x20       /* float */
#define W_FLAGS        0x44       /* 4 = release (the widget task removes itself) */
#define M_RATE         384
#define M_TIME         392
#define M_FLAG_LOOP    0x4

#define STATS_WEAPON        180
#define STATS_SHIELD        182
#define STATS_ACCESSORY     184
#define STATS_TASK_PRIMARY  248
#define STATS_TASK_SECONDARY 256
#define STATS_TASK_TERTIARY 264
#define SS_MODEL_SECONDARY  224
#define SS_MODEL_PRIMARY    232
#define SS_MODEL_TERTIARY   240
#define EQW_ABILITY         32
#define EQW_FORCE_HIDE      0x20000u

#define GSF_FADE_       0x8000000u
#define GSF_ARRIVING_   0x800000u
#define GSF_NOT_GAME    0x401000u

#define AT(T, p, off) (*(T *)((uint8_t *)(p) + (off)))

typedef void  (__fastcall *ActorFn)(void *actor);
typedef void  (__fastcall *DestroyFn)(void *actor, void *arg);
typedef void *(__fastcall *SpawnAtPosFn)(void *parent, uint16_t chr, char mode, int x, int y);
typedef void  (__fastcall *ApplyAnimFn)(void *model, void *archive);
typedef void *(__fastcall *LoadFn)(int index, int flags, int64_t a3, int64_t a4);
typedef void  (__fastcall *ReleaseFn)(int index, int a2);
typedef void  (__fastcall *AttachFn)(void *actor, int index, int mode);
typedef void *(__fastcall *EquipFn)(void *actor, int16_t item, float spawnTime, void *slot, float flourish);
typedef void  (__fastcall *EmoteFn)(void *actor, int icon);
typedef uint8_t *(__fastcall *SpriteSpawnFn)(void *parent, uint32_t *args, uint8_t kind);
typedef void  (__fastcall *WidgetPosFn)(void *widget, int x, int y);
typedef uint16_t (__fastcall *U16Fn)(void);
typedef uint16_t (__fastcall *ActorU16Fn)(void *actor);
typedef void *(__fastcall *SfxFn)(uint32_t id, int x, int y, float vol);
typedef int64_t (__fastcall *AnimOpFn)(void *animTask);
typedef void  (__fastcall *EffectFn)(void *task, uint16_t kind, int16_t level);
typedef void  (__fastcall *KindFn)(void *task, void *actor);                  /* g_effectKindSpawnTable entry */
typedef int64_t (__fastcall *DispatchFn)(void *task, uint16_t slot, void *payload);
typedef int64_t (__fastcall *TriggerFn)(void *task, uint16_t id, void *payload);
typedef uint8_t *(__fastcall *GetDataFn)(int index);
typedef void  (__fastcall *DecHpFn)(void *actor, int amount);
typedef void  (__fastcall *NumStyleFn)(void *actor, int value, int x, int y, int16_t crit);

/* ---------------------------------------------------------------- tuning */
#define RING           16         /* messages kept per peer */
#define INTERP_DELAY   6          /* render this many sender ticks behind the newest message */
#define STALE_TICKS    90         /* no message for this long: despawn */
#define TELEPORT_Q12   (64 << 12)
#define KEEP_CLIPS     8
#define MAX_ACT        12         /* live + waiting-for-destroy entries */
#define SEQ_BASE       (1u << 20)
#define HELD_STALE     600        /* a remote player's barn monsters count as "out" this long after its last message */
#define MAX_SUSP       24         /* suspended barn actors (live + orphaned after a world teardown) */
#define FARM_RECORDS   200
#define MNG_SLOTS      11
/* g_MonsterFarmTable record (MonsterFarmRecord_t) */
#define MFR_SIZE       36
#define MFR_HOME       21         /* u8 home barn room (level_proxy) */
#define MFR_ROOM       22         /* u16 room it is in (species_alt): the barn spawns it when this == the room */
#define MFR_X          26
#define MFR_Y          28
#define MFR_FLAGS      32         /* 0x1000 used, 0x800 spawn-as-companion request, 0x100 in a party, 0x80 has an
                                     actor on this PC, 0x20 set on joining, 0x70 work state, 0x600 grazing area */
#define MFF_IN_PARTY   0x100u
#define MFF_SPAWNED    0x80u
#define EMOTE_MAX      28         /* ActionConstructor_EmotionIcon (+0xC6920) handles icons 1..0x1C */
#define PFXQ           12         /* v5: queued player effects per peer */
#define PFX_LOGS       24         /* v5: casts logged per session (both ends) */
#define HEALQ          8          /* partyheal: heals waiting to be sent / applied */

typedef struct {
    uint8_t  *actor;              /* NULL = free entry */
    int       dying;              /* kill flag set, destroy not seen yet */
    int       peer, slot;         /* owner (puppet slot 1..3, CSLOT_*) */
    uint8_t   gen;
    uint16_t  chr;
    DestroyFn origDestroy;
    uint16_t  keep[KEEP_CLIPS];
    int       nkeep;
    int       animDirty;
    int       hide;
    uint16_t  eqId[3];
    int       eqValid;
    uint8_t  *eqTask[3];
    int       emoInit;            /* emote state taken over from the stream (first tick after spawn) */
    uint8_t   emo;                /* CompState.emote last applied */
    uint32_t  emoSu;              /* stream position of the message it came from */
    int       ko;                 /* CSF_KO last seen (log only) */
    uint8_t   ail;                /* v3: CompState.ailments of the sampled message (status icon) */
    uint8_t   hpq;                /* v3: CompState.hp_q8 */
    uint8_t   hpOk;               /* v3: hpq is an HP (stats present), and not the ridden mount */
    int       sfxInit;            /* v3: sound numbering taken over from the stream */
    uint8_t   sfxSeq;             /* v3: CompState.sfx_seq last played */
    uint32_t  sfxSu;              /* v3: stream position of the message it came from */
    int       fxInit;             /* v4: effect numbering taken over from the stream */
    uint8_t   fxSeq;              /* v4: CompState.fx_seq last cast */
    uint32_t  fxSu;               /* v4: stream position of the message it came from */
} Act;

typedef struct { uint32_t su; uint8_t have, count; CompState e[COMP_MAX]; uint16_t map; } Snap;
typedef struct { uint8_t *parent, *task; uint8_t cast_seq, root, misses; uint32_t seen_su, check_su; } PfxRoot;
typedef struct { uint8_t *task; void *post; uint8_t peer, cast_seq, root, node; uint32_t seen; } PfxHook;

typedef struct {
    Snap     ring[RING];
    int      any;
    uint16_t newest;
    uint32_t newestU;
    uint32_t rxTick;
    uint16_t map;                 /* map of the newest message */
    double   play;
    int      playValid;
    int      act[COMP_MAX];       /* index into s_act per slot, -1 = none */
    uint8_t *mountSet;            /* what we last gave puppet_set_mount */
    uint32_t spawnFails[COMP_MAX];
    uint16_t failChar[COMP_MAX];
    uint8_t  held[COMP_MAX];      /* farm record + 1 of each entry of the newest message (0 = none) */
    uint32_t heldTick;            /* s_tick of that message */
    /* v5: the player's own effects, cast on its puppet when the puppet's playback reaches them */
    int      pfxInit;             /* numbering taken over from the stream */
    uint8_t  pfxSeq;              /* PlayerFxBlock.seq last queued */
    int      pfxN;
    struct { PlayerFx f; uint32_t at; } pfxQ[PFXQ];   /* oldest first; at = s_tick when queued */
    PfxRoot  pfxRoots[PFX_ROOTS];
    PlayerFxVisualBlock pfxVisualPrev, pfxVisualNow;
    uint32_t pfxVisualPrevSu, pfxVisualNowSu;
    int      pfxVisualHave;
    /* partyheal: the heals this player's casts sent to this PC (spellfx.h sfx_heal_new) */
    int      healInit;
    uint16_t healLast;
} Peer;

/* a barn actor suspended while another player has its monster out */
typedef struct {
    uint8_t  *actor, *task;       /* actor NULL = free entry */
    void     *tick, *post;        /* originals */
    DestroyFn destroy;
    int16_t   slot;               /* farm record */
    int       orphan;             /* world torn down: only the destroy chain is left */
} Susp;

static int      s_ok;
static uint32_t s_tick;
static Peer     s_peer[PUPPET_MAX_PEERS + 1];
static Act      s_act[MAX_ACT];
static int      s_echo;
static int32_t  s_echoDx;               /* v5: mode=local echo: x shift of the player effects being received */
/* sender */
static uint8_t *s_capActor[COMP_MAX];
static uint8_t  s_capGen[COMP_MAX];
static int      s_okEmote;
static uint8_t *s_emoActor[COMP_MAX];   /* emote watch: actor, its last +320, shows seen */
static uint32_t s_emoLast[COMP_MAX];
static uint8_t  s_emoSeq[COMP_MAX];
static Susp     s_susp[MAX_SUSP];
static int      s_okIcon;               /* v3: status icon functions as expected */
static int      s_okSfx;                /* v3: Sfx_PlayAtWorldPos as expected (receiver replays) */
static int      s_capSfx;               /* v3: sender hooks in (op 45 entry and/or voice sites) */
static uint8_t  s_sfxSeq[COMP_MAX];     /* sender: sounds seen per slot (mod 256) */
static uint32_t s_sfxId[COMP_MAX][COMP_SFX];   /* sender: the newest sound ids per slot, newest first */
static int      s_okFx;                 /* v4: receiver replays effects (Effect_ApplyByKindAndSpawn as expected, pvp.c's pair patch in) */
static int      s_pairOk;               /* v4: pvp.c's pair patch is in, so companions_pair_filter sees every pair */
static int      s_okBoss;               /* v4: boss companions shown (pair filter in, boss-branch bytes as expected) */
static int      s_capFx;                /* v4: sender hook in (op 43 entry) */
static uint8_t  s_fxSeq[COMP_MAX];      /* sender: effect casts seen per slot (mod 256) */
static CompFx   s_fxRec[COMP_MAX][COMP_FX];    /* sender: the newest casts per slot, newest first */
static int      s_capPfx43, s_capPfx42; /* v5: sender: the player's op 43 casts / op 42 actions are recorded */
static int      s_okPfx;                /* v5: receiver casts player effects on puppets */
static uint8_t  s_pfxSeq;               /* sender: the player's effects seen (mod 256) */
static PlayerFx s_pfxRec[PFX_MAX];      /* sender: the newest ones, newest first (op 0 = none) */
static PfxRoot  s_pfxRoots[PFX_ROOTS];  /* sender: active player-effect task roots */
static PfxHook  s_pfxHooks[PFX_HOOKS];  /* receiver: apply caster transform after an effect actor's tick */
static int      s_pfxLogTx, s_pfxLogRx;
static struct { Act *entry; uint8_t *actor; CompState state; uint32_t srcU; } s_fxPending[PUPPET_MAX_PEERS + 1][COMP_MAX];
static int      s_okHeal;               /* partyheal: heals are sent and applied (functions as expected, s_okPfx) */
static uint16_t s_healSerial;           /* sender: heals sent (each cast that reached another player) */
static MsgPartyHeal s_healOut[HEALQ];   /* sender: to send (oldest first) */
static int      s_healOutN;
static struct { int from; PartyHeal h; } s_healIn[HEALQ];   /* target: to apply in companions_tick */
static int      s_healInN;
static int      s_healLogTx, s_healLogRx, s_healNoData;

static uint8_t **party(void)  { return (uint8_t **)RF4(CMP_RVA_g_playerActor); }
static uint32_t gsf(void)     { return RF4V(uint32_t, CMP_RVA_g_globalGameStateFlags); }
static uint16_t room_id(void) { return RF4V(uint16_t, CMP_RVA_g_currentRoomId); }
static int scene_on(void)     { return RF4V(void *, CMP_RVA_g_currentScene) != NULL; }

static int world_ok(void)
{
    return party()[0] && RF4V(void *, CMP_RVA_g_currentMapTask) && !(gsf() & (GSF_ARRIVING_ | GSF_NOT_GAME));
}
static int field_ok(void) { return world_ok() && !(gsf() & GSF_FADE_); }

static int boss_char(uint16_t c) { return c >= 200 && c <= 253; }

/* char ids whose Actor_SpawnAtPos path only builds an actor (see companions.h); v4: bosses with their two
 * global side effects undone (spawn) */
static int char_supported(uint16_t c)
{
    return (c >= 1 && c < 48) || (c >= 48 && c < 200) || (c >= 359 && c < 392) || (s_okBoss && boss_char(c));
}

/* npcs.c: 1 = this PC's town copy of villager c is hidden by the villager sync (another player has
 * it in its party, or the map authority does not have it here). Without npcs.c it links to 0. */
int npcs_villager_hidden(uint16_t c);
int companions_npcs_hidden_fallback(uint16_t c) { (void)c; return 0; }
#pragma comment(linker, "/alternatename:npcs_villager_hidden=companions_npcs_hidden_fallback")

/* The villager has its own visible actor on this PC (standing on this map, or this player's
 * companion). A town copy that npcs.c hides does not count: the remote companion is the one shown. */
static int villager_here(uint16_t c)
{
    uint8_t **tbl = RF4V(uint8_t **, CMP_RVA_g_npcRecordTable), *rec;
    if (!tbl || c >= 48) return 0;
    rec = tbl[c];
    return rec && AT(void *, rec, 0x40) != NULL && !npcs_villager_hidden(c);
}

static int task_killed(const uint8_t *a)
{
    const uint8_t *t = a ? AT(uint8_t *, a, A_TASK) : NULL;
    return !t || (AT(uint32_t, t, T_FLAGS) & TF_KILL);
}

static Act *act_of(const void *actor)
{
    int i;
    if (!actor) return NULL;
    for (i = 0; i < MAX_ACT; i++) if (s_act[i].actor == actor) return &s_act[i];
    return NULL;
}

static void keep_clip(Act *e, uint16_t id)
{
    int i;
    for (i = 0; i < e->nkeep; i++) if (e->keep[i] == id) return;
    if (e->nkeep == KEEP_CLIPS) {
        ((ReleaseFn)RF4(CMP_RVA_nsFileArchive_Release))(e->keep[0], 0);
        memmove(e->keep, e->keep + 1, sizeof e->keep[0] * (KEEP_CLIPS - 1));
        e->nkeep--;
    }
    ((LoadFn)RF4(CMP_RVA_nsFileArchive_Load))(id, 0x40, 0, 0);
    e->keep[e->nkeep++] = id;
}

/* ---------------------------------------------------------------- task hooks */

static void __fastcall comp_noop(void *actor) { (void)actor; }
static void status_icon(Act *e, uint8_t *a);

static void __fastcall comp_posttick(void *actor)
{
    uint8_t *a = (uint8_t *)actor, *node = AT(uint8_t *, a, A_NODE);
    Act *e;
    if (AT(uint32_t, a, A_MISC) & 4) return;   /* culled this frame */
    if (!node) return;
    puppet_sync_node(actor, 1);   /* = Actor_SyncSceneNodeTransformAndAnim, one shadow at most (puppet.h) */
    e = act_of(a);
    if (e && (e->hide || e->dying)) AT(uint32_t, node, N_FLAGS) |= 1;   /* the sync cleared it; drawing runs after the tick */
    if (e && s_okIcon) __try { status_icon(e, a); } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static void __fastcall comp_destroy(void *actor, void *arg)
{
    Act *e = act_of(actor);
    DestroyFn orig = (e && e->origDestroy) ? e->origDestroy : (DestroyFn)RF4(CMP_RVA_Actor_DestroyAndFreeResources);
    puppet_mount_gone(actor);   /* a rider's node must not read this actor's signal slot after this */
    puppet_shadow_forget(actor);
    puppet_dizzy_forget(actor);   /* stunfx: its chicks die with its task */
    if (e) {
        int i;
        Peer *p = (e->peer >= 1 && e->peer <= PUPPET_MAX_PEERS) ? &s_peer[e->peer] : NULL;
        for (i = 0; i < e->nkeep; i++) ((ReleaseFn)RF4(CMP_RVA_nsFileArchive_Release))(e->keep[i], 0);
        if (p && e->slot >= 0 && e->slot < COMP_MAX && p->act[e->slot] == (int)(e - s_act)) p->act[e->slot] = -1;
        if (p && p->mountSet == actor) p->mountSet = NULL;
        memset(e, 0, sizeof *e);
    }
    orig(actor, arg);
}

/* ---------------------------------------------------------------- spawn / despawn */

static void despawn(Peer *p, int slot, const char *why)
{
    Act *e;
    int idx = p->act[slot];
    if (idx < 0) return;
    p->act[slot] = -1;
    e = &s_act[idx];
    if (!e->actor || e->dying) return;
    puppet_mount_gone(e->actor);
    if (p->mountSet == e->actor) p->mountSet = NULL;
    e->dying = 1;
    if (!task_killed(e->actor)) AT(uint32_t, AT(uint8_t *, e->actor, A_TASK), T_FLAGS) |= TF_KILL;
    mp_log("companions: peer %d slot %d char %u despawned (%s)", e->peer, slot, e->chr, why);
}

static Act *spawn(int peer, const CompState *s)
{
    Act *e = NULL;
    uint8_t *task, *a;
    int i;
    for (i = 0; i < MAX_ACT; i++) if (!s_act[i].actor) { e = &s_act[i]; break; }
    if (!e)   /* destroys never seen (world teardown): reclaim a dying entry, leaking its clip refs */
        for (i = 0; i < MAX_ACT; i++) if (s_act[i].dying) { e = &s_act[i]; memset(e, 0, sizeof *e); break; }
    if (!e) return NULL;
    if (boss_char(s->char_id)) {
        /* v4: Actor_SpawnByCharId's boss branch (mode 0) has two side effects outside the actor, undone here:
         *  - the boss BGM (+0x15B643): BGM_SwitchWithCrossfade and g_currentBossState +200 = its id, only while
         *    g_currentBossState is set and its +200 is 0. +200 is held nonzero for the call (nothing else in the
         *    spawn reads it) and put back to 0, so the music is not switched and no boss fight is recorded;
         *  - KillAggregate_SetOrClearAttacker (+0x9CCD0, called at +0x15C387 for every 0x800 char but 237): the
         *    actor goes into the camera player task's work +40 (or +48 when +40 holds another); both are put back.
         *    Its other branch (g_globalGameStateFlags 0x1000, the co-op player tasks) cannot run: world_ok.
         * The rest of the branch stays on the puppet: status 0x800 / control +568 0x40 (its readers are per-actor
         * code that never runs for a puppet: hits, defeat, items, taming, AI, status ticks; the node sync tilts a
         * state-13 boss as on the sender), the spawn effects and actions of 202 / 203 (kind 0x1C2), 225 (0x1C3),
         * 238 (action 0xC6), 240 / 241 (0xA5 / 0xA6), 242..245 (0xC2 / 0xC3), all in the puppet's task subtree,
         * so companions_pair_filter keeps their volumes from hitting anything. */
        uint8_t *bs = RF4V(uint8_t *, CMP_RVA_g_currentBossState), *ct = RF4V(uint8_t *, CMP_RVA_g_currentPlayerTaskForCamera);
        uint8_t *cw = ct ? AT(uint8_t *, ct, T_WORK) : NULL;
        void *slot40 = cw ? AT(void *, cw, 40) : NULL, *slot48 = cw ? AT(void *, cw, 48) : NULL;
        int held = bs && !AT(int32_t, bs, 200);
        if (gsf() & 0x1000) return NULL;
        if (held) AT(int32_t, bs, 200) = 1;
        task = (uint8_t *)((SpawnAtPosFn)RF4(CMP_RVA_Actor_SpawnAtPos))(RF4V(void *, CMP_RVA_g_gameMainTask), s->char_id, 0, s->x, s->y);
        if (held) AT(int32_t, bs, 200) = 0;
        if (cw) { AT(void *, cw, 40) = slot40; AT(void *, cw, 48) = slot48; }
    } else
        task = (uint8_t *)((SpawnAtPosFn)RF4(CMP_RVA_Actor_SpawnAtPos))(RF4V(void *, CMP_RVA_g_gameMainTask), s->char_id, 0, s->x, s->y);
    a = task ? AT(uint8_t *, task, T_WORK) : NULL;
    if (!a) { mp_log("companions: spawn of char %u failed", s->char_id); return NULL; }
    memset(e, 0, sizeof *e);
    e->actor = a;
    e->peer = peer;
    e->slot = s->slot;
    e->gen = s->gen;
    e->chr = s->char_id;
    e->animDirty = 1;
    /* hooks: no AI / schedule tick, render-sync-only post-tick, our destroy */
    AT(void *, task, T_PRE_TICK)  = RF4(CMP_RVA_Actor_PreTickFrameCleanupAndDecay);
    AT(void *, task, T_TICK)      = (void *)comp_noop;
    AT(void *, task, T_POST_TICK) = (void *)comp_posttick;
    if (AT(void *, task, T_DESTROY) != (void *)comp_destroy) {
        e->origDestroy = AT(DestroyFn, task, T_DESTROY);
        AT(void *, task, T_DESTROY) = (void *)comp_destroy;
    }
    AT(void *, a, A_CB_ANIM_END) = (void *)comp_noop;
    /* no save record (NPC block / farm block), no trigger zones, not wild, never party */
    AT(uint32_t, a, A_STATUS) &= ~(SF_NPC | SF_WILD | SF_PARTY | SF_RIDING);
    AT(int16_t, a, A_FARM_SLOT) = -1;
    AT(uint32_t, a, A_CONTROL) |= 0xC0;
    memset(a + A_VEL, 0, 12);
    AT(int32_t, a, A_X) = s->x;
    AT(int32_t, a, A_Y) = s->y;
    AT(int32_t, a, A_Z) = s->z;
    memcpy(a + A_PREV, a + A_X, 12);
    AT(uint16_t, a, A_FACING) = AT(uint16_t, a, A_FACING2) = s->facing;
    mp_log("companions: peer %d slot %d char %u spawned (%s, model %u)", peer, s->slot, s->char_id,
           s->char_id < 48 ? "villager" : boss_char(s->char_id) ? "boss" : "monster", AT(uint32_t, a, A_MODEL_RES));
    return e;
}

/* ---------------------------------------------------------------- appearance, animation, held models */

static void apply_appearance(Act *e, uint8_t *a, const CompState *s)
{
    if (s->scale) AT(int32_t, a, A_SCALE) = AT(int32_t, a, A_SCALE + 4) = AT(int32_t, a, A_SCALE + 8) = s->scale;
    if (!s->model_res || s->model_res >= 0x8000 || s->model_res == AT(uint32_t, a, A_MODEL_RES)) return;
    if (!charmodel_is_model_file(s->model_res)) return;   /* secgame, as puppet.c: a texture row would crash Resource_AttachToTask */
    if (s->model_base) AT(uint16_t, a, A_MODEL_BASE) = s->model_base;
    if (s->anim_base) AT(uint16_t, a, A_ANIM_BASE) = s->anim_base;
    AT(uint16_t, a, A_OUTFIT) = s->outfit;
    ((AttachFn)RF4(CMP_RVA_Resource_AttachToTask))(a, s->model_res, 1);
    e->animDirty = 1;
    mp_log("companions: char %u model -> %u", e->chr, s->model_res);
}

static void apply_anim(Act *e, uint8_t *a, const CompState *s, float t)
{
    uint8_t *model = AT(uint8_t *, a, A_MODEL);
    uint32_t cur = AT(uint32_t, a, A_ANIM_ID);
    float rate = s->rate_q8 / 256.0f;
    if (!model) return;
    if (s->anim && s->anim < 0x8000 && charmodel_is_clip_file(s->anim) && (s->anim != cur || e->animDirty)) {   /* nsFileArchive_Load (+0x241A50) checks no range */
        void *arc = ((LoadFn)RF4(CMP_RVA_nsFileArchive_Load))(s->anim, 0x40, 0, 0);
        if (arc) {
            AT(uint32_t, a, A_ANIM_ID) = s->anim;
            ((ApplyAnimFn)RF4(CMP_RVA_Actor_ApplyAnimArchiveToWidget))(model, arc);
            if (cur) ((ReleaseFn)RF4(CMP_RVA_nsFileArchive_Release))((int)cur, 0);
            keep_clip(e, s->anim);
        }
        e->animDirty = 0;
    }
    AT(int32_t, a, A_ACTION_STATE) = s->action_state;
    if (s->flags & CSF_LOOP) AT(uint32_t, model, N_FLAGS) |= M_FLAG_LOOP;
    else AT(uint32_t, model, N_FLAGS) &= ~M_FLAG_LOOP;
    if (rate == 0.0f) rate = 1.0f / 1024;   /* the sync's anim tick adds the rate, so pre-subtract it */
    AT(float, model, M_RATE) = rate;
    AT(float, model, M_TIME) = ng_clip_time(t) - rate;   /* secgame: never a received NaN */
}

static const int s_taskOff[3] = { STATS_TASK_PRIMARY, STATS_TASK_SECONDARY, STATS_TASK_TERTIARY };
static const int s_slotOff[3] = { SS_MODEL_PRIMARY, SS_MODEL_SECONDARY, SS_MODEL_TERTIARY };
static const uint8_t s_hideBit[3] = { PEQ_HIDE_PRIMARY, PEQ_HIDE_SECONDARY, PEQ_HIDE_TERTIARY };

/* villagers only (monsters get their fixed models from Actor_SpawnByCharId): puppet.c's
 * apply_equipment, i.e. the visual half of Player_OnEquipChanged (which Npc_ReapplyEquipSlots runs
 * for companions on the sender) */
static void apply_equipment(Act *e, uint8_t *a, const CompState *s)
{
    uint8_t *stats = AT(uint8_t *, a, A_STATS), *slot = AT(uint8_t *, a, A_SIGNAL_SLOT);
    EquipFn equip = (EquipFn)RF4(CMP_RVA_Actor_EquipStartingItemByNpcParam);
    uint16_t want[3];
    int k;
    if (!stats || !slot || e->chr >= 48) return;
    want[0] = s->weapon & 0x7FFF; want[1] = s->shield; want[2] = s->accessory & 0x7FFF;
    /* secgame: Actor_EquipStartingItemByNpcParam (+0xD4630) reads g_itemDatabase->metadata[id & 0x7FFF] unchecked */
    for (k = 0; k < 3; k++) if ((want[k] & 0x7FFF) >= NG_ITEM_IDS) want[k] = 0;
    if (!e->eqValid || memcmp(want, e->eqId, sizeof want)) {
        for (k = 0; k < 3; k++) {
            uint8_t *t = AT(uint8_t *, stats, s_taskOff[k]);
            if (t) AT(uint32_t, t, T_FLAGS) |= TF_KILL;
            AT(void *, stats, s_taskOff[k]) = NULL;
            AT(void *, slot, s_slotOff[k]) = NULL;
        }
        AT(uint16_t, stats, STATS_WEAPON) = AT(uint16_t, stats, STATS_SHIELD) = AT(uint16_t, stats, STATS_ACCESSORY) = 0;
        if (want[0]) equip(a, (int16_t)want[0], 0.0f, NULL, 0.0f);
        if (want[1] & 0x8000) AT(uint16_t, stats, STATS_SHIELD) = want[1];
        else if (want[1]) equip(a, (int16_t)want[1], 0.0f, NULL, 0.0f);
        if (want[2]) equip(a, (int16_t)want[2], 0.0f, NULL, 0.0f);
        for (k = 0; k < 3; k++) e->eqTask[k] = AT(uint8_t *, stats, s_taskOff[k]);
        memcpy(e->eqId, want, sizeof want);
        e->eqValid = 1;
    }
    for (k = 0; k < 3; k++) {
        uint8_t *t = e->eqTask[k], *w;
        if (!t || AT(uint8_t *, stats, s_taskOff[k]) != t) continue;
        w = AT(uint8_t *, t, T_WORK);
        if (!w) continue;
        if (s->equip_hide & s_hideBit[k]) AT(uint32_t, w, EQW_ABILITY) |= EQW_FORCE_HIDE;
        else AT(uint32_t, w, EQW_ABILITY) &= ~EQW_FORCE_HIDE;
    }
}

/* ---------------------------------------------------------------- emotes */

static void show_emote(uint8_t *a, int icon)
{
    __try { ((EmoteFn)RF4(CMP_RVA_Actor_ShowEmote))(a, icon); } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

/* Receiver: replay the sender's bubble on the puppet. A new (icon, counter) from a newer message than
 * the last applied one shows the icon (Actor_ShowEmote decides, as on the sender, whether an icon >= 16
 * that is up already restarts) or, for icon 0, clears it (+572 bit 0x20 ends a looping bubble). The
 * bubble is a child task of the actor (action 143, ActionConstructor_EmotionIcon +0xC6920) and dies with
 * it. On the first tick only the looping icons 22..25 (that constructor's sprite flag 4: they last until
 * cleared) are shown; +320 keeps an ended one-shot icon, which must not pop up when the puppet appears. */
static void apply_emote(Act *e, uint8_t *a, const CompState *s, uint32_t su)
{
    int icon = CEMO_ICON(s->emote), prev = CEMO_ICON(e->emo);
    if (!s_okEmote) return;
    if (icon > EMOTE_MAX) icon = 0;
    if (!e->emoInit) {
        e->emoInit = 1; e->emo = s->emote; e->emoSu = su;
        if (icon >= 22 && icon <= 25 && !e->hide) show_emote(a, icon);
        return;
    }
    if (su <= e->emoSu) return;   /* the drift correction stepped back to an older message */
    e->emoSu = su;
    if (s->emote == e->emo) return;
    e->emo = s->emote;
    if (icon) { if (!e->hide) show_emote(a, icon); }
    else if (prev) show_emote(a, 0);
}

/* Sender: watch +320 of the actor in each slot (every frame and at capture). A change to a nonzero icon
 * counts as a show. Limit: the game re-showing the icon that +320 already holds (icons < 16 restart in
 * Actor_ShowEmote) changes nothing that can be seen here, so that repeat is not sent. */
static void emote_watch(int slot, uint8_t *a)
{
    uint32_t v = a ? AT(uint32_t, a, A_EMOTE) : 0;
    if (a != s_emoActor[slot]) { s_emoActor[slot] = a; s_emoLast[slot] = v; return; }
    if (v != s_emoLast[slot]) { s_emoLast[slot] = v; if (v) s_emoSeq[slot]++; }
}

/* ---------------------------------------------------------------- status icon (v3) */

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

static int actor_paused(const uint8_t *a)
{
    uint8_t *task = a ? AT(uint8_t *, a, A_TASK) : NULL, *pool = task ? AT(uint8_t *, task, T_POOL) : NULL;
    return !pool || AT(uint32_t, pool, 112) || AT(uint32_t, pool, 116);
}

/* The status-condition icon over a puppet, as Actor_TickStatusConditionDamageAndIcon (+0xA5440) draws it
 * from Actor_PostTickEnvironmentalAndStatusDamage (+0xA0530) on the sender: icon sheet 2246
 * (Sprite_SpawnFromItemId, a child of the actor's task, so it dies with the puppet), frame = the condition,
 * every 64 frames the next one when several are set, bobbing above the head; hidden while the pool is
 * paused, the actor is dying, the player camera runs or +0x234 bits 8..9 count down. The conditions are
 * the sender's (CompState.ailments) and are not written to the puppet's +0xB4: only the drawing is copied,
 * the poison HP loss, cold RP drain, sleep knockdown and faint of that function never run here (the same
 * code as monsters.c's status_icon for mirrors). Called from the post-tick, after the node sync. */
static void status_icon(Act *e, uint8_t *a)
{
    uint8_t *w = AT(uint8_t *, a, A_ICON), *wn, *mt, *gm = RF4V(uint8_t *, CMP_RVA_g_gameMainTask);
    uint32_t ail = e->ail & 0x3F, frame = 0;   /* the main task's frame counter (work +0) */
    int32_t camx = 0, camy = 0, x, y, hh;
    if (gm && AT(uint32_t *, gm, T_WORK)) frame = *AT(uint32_t *, gm, T_WORK);
    if (e->dying || task_killed(a) || !ail) { icon_release(a); return; }   /* the "no condition" branch */
    if (!w) {
        uint32_t args[5] = { 2246, 0, 0, 0, 0x50 };
        uint8_t *sig = AT(uint8_t *, a, A_SIGNAL_SLOT);
        if (AT(uint32_t, a, A_CONTROL) & 0x40000000) return;
        w = ((SpriteSpawnFn)RF4(CMP_RVA_Sprite_SpawnFromItemId))(AT(void *, a, A_TASK), args, 0);
        if (!w) return;
        if ((wn = AT(uint8_t *, w, W_NODE)) != NULL) { AT(float, wn, 0x324) = 0.3125f; AT(float, wn, 0x328) = 1.0f / 3.0f; }
        AT(uint8_t *, a, A_ICON) = w;
        AT(uint32_t, w, W_FRAME) = low_bit(ail);
        if (sig && AT(int32_t, sig, 0xD8) < 0 && (wn = AT(uint8_t *, w, W_NODE)) != NULL) { AT(float, w, W_DEPTH) = 35.0f; AT(float, wn, 0x58) = 35.0f; }
    }
    wn = AT(uint8_t *, w, W_NODE);
    if (actor_paused(a) || (AT(uint32_t, a, A_CONTROL) & 0x40000000) || e->hide
        || ((U16Fn)RF4(CMP_RVA_Game_IsPlayerCameraTickActive))() || (AT(uint32_t, a, A_ICON_HOLD) & 0x300)) {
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
    if ((mt = RF4V(uint8_t *, CMP_RVA_g_currentMapTask)) != NULL && (mt = AT(uint8_t *, mt, T_WORK)) != NULL) {
        camx = AT(int32_t, mt, 0x2C);
        camy = AT(int32_t, mt, 0x30);
    }
    x = (AT(int32_t, a, A_X) >> 12) - camx + AT(int32_t, a, A_TILE_X);
    y = ((AT(int32_t, a, A_Y) + AT(int32_t, a, A_Z)) >> 12) - AT(int32_t, a, A_ICON_LIFT) - camy - 12
        + (*(const int16_t *)((const uint8_t *)RF4(CMP_RVA_g_sinCosTableQ12) + ((frame & 0x3F) << 8)) >> 11)
        + AT(int32_t, a, A_TILE_Y);
    hh = AT(uint16_t, a, A_HEAD_H);
    y += ((ActorU16Fn)RF4(CMP_RVA_Actor_IsKnockoutPose))(a) ? (hh >> 2) - hh : -hh;
    ((WidgetPosFn)RF4(CMP_RVA_Widget_SetPosition))(w, x, y);
    if (wn) AT(uint32_t, wn, N_FLAGS) &= ~1u;
}

/* ---------------------------------------------------------------- sounds (v3)
 * Sender: a sound the game plays for one of this PC's streamed actors is numbered per slot and the newest
 * COMP_SFX ids ride in every message (a lost message loses nothing while sounds are sparse). Two sources:
 *   - op 45 of an attack timeline (AnimEvent_Op45_PlaySfxAtActor +0xACCB0: weapon swings, monster cries),
 *     through its g_animEventOpHandlerTable entry: the anim task names the actor (+0x20), op +4 the sound;
 *   - the villager voice functions' Sfx_PlayAtWorldPos calls (k_voiceSites), whose position is the actor's
 *     +0x58 / +0x5C: the streamed actor standing exactly there, unless the player stands there too (a rider
 *     on its mount, or the player's own voice through the same functions).
 * Receiver: each newly numbered id from a message newer than the last applied one is played once with
 * Sfx_PlayAtWorldPos at the puppet (distance falloff to this PC's player as in the game), not while the
 * puppet is hidden. The sounds of an emote (Actor_ShowEmote) are not streamed: the replayed emote plays
 * them. Not covered: sounds the game plays from other functions (hit sounds in Combat_*, status damage). */

static void own_actors(uint8_t *out[COMP_MAX], uint8_t **mountOut);

static void sfx_push(int slot, uint32_t id)
{
    if (!id || slot < 0 || slot >= COMP_MAX) return;
    memmove(&s_sfxId[slot][1], &s_sfxId[slot][0], sizeof(uint32_t) * (COMP_SFX - 1));
    s_sfxId[slot][0] = id;
    s_sfxSeq[slot]++;
}

static void sfx_note_actor(const uint8_t *actor, uint32_t id)
{
    uint8_t *own[COMP_MAX], *mount;
    int k;
    if (!s_ok || !actor || !id || !world_ok()) return;
    own_actors(own, &mount);
    for (k = 0; k < COMP_MAX; k++) if (own[k] == actor) { sfx_push(k, id); return; }
}

static int64_t __fastcall op45_hook(void *animTask)
{
    __try {
        uint8_t *t = (uint8_t *)animTask, *a = t ? AT(uint8_t *, t, 0x20) : NULL, *op = t ? AT(uint8_t *, t, 0x18) : NULL;
        if (a && op) { sfx_note_actor(a, AT(uint32_t, op, 4)); bodysfx_note_timeline(a, AT(uint32_t, op, 4)); }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return ((AnimOpFn)RF4(CMP_RVA_AnimEvent_Op45))(animTask);
}

static void *__fastcall voice_sfx_hook(uint32_t id, int x, int y, float vol)
{
    __try {
        uint8_t *own[COMP_MAX], *mount, *me;
        int k;
        if (s_ok && id && world_ok() && (me = party()[0]) != NULL && !(AT(int32_t, me, A_X) == x && AT(int32_t, me, A_Y) == y)) {
            own_actors(own, &mount);
            for (k = 0; k < COMP_MAX; k++)
                if (own[k] && AT(int32_t, own[k], A_X) == x && AT(int32_t, own[k], A_Y) == y) { sfx_push(k, id); break; }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return ((SfxFn)RF4(CMP_RVA_Sfx_PlayAtWorldPos))(id, x, y, vol);
}

/* Receiver: the sounds of a sampled message that the puppet has not played yet. */
static void apply_sfx(Act *e, uint8_t *a, const CompState *s, uint32_t su)
{
    uint8_t d;
    int i, n;
    if (!s_okSfx) return;
    if (!e->sfxInit) { e->sfxInit = 1; e->sfxSeq = s->sfx_seq; e->sfxSu = su; return; }   /* old sounds: not replayed */
    if (su <= e->sfxSu) return;   /* the drift correction stepped back to an older message */
    e->sfxSu = su;
    d = (uint8_t)(s->sfx_seq - e->sfxSeq);
    if (!d || d >= 128) return;
    e->sfxSeq = s->sfx_seq;
    if (e->hide) return;
    n = d < COMP_SFX ? d : COMP_SFX;
    for (i = n - 1; i >= 0; i--)   /* oldest first */
        if (s->sfx[i]) {
            __try { ((SfxFn)RF4(CMP_RVA_Sfx_PlayAtWorldPos))(s->sfx[i], AT(int32_t, a, A_X), AT(int32_t, a, A_Y), 1.0f); }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
}

/* ---------------------------------------------------------------- effects (v4)
 * Sender: op 43 of a party-slot companion's attack timeline (AnimEvent_Op43_TriggerEffectKind +0xAC940, through
 * its g_animEventOpHandlerTable entry) picks the kind (a literal operand, or for operand 0 / -1 the actor's
 * stats / weapon element) and calls Effect_ApplyByKindAndSpawn (+0xECEC0, at +0xACC14, where monsters.c's
 * effect_hook sits). That function writes g_currentEffectLevel and g_currentEffectKind (+0xED1CD / +0xED1D7)
 * only once every gate passed (seal, anti-magic map, RP), right before the kind handler runs. So op43_hook
 * parks a sentinel in g_currentEffectKind around the original: a changed value is the kind that was cast, with
 * the level beside it; an unchanged one is put back (nothing in op 43 before that store reads it). With a
 * literal operand the kind must equal it (a summon's spawned monster could cast inside the call; such a cast is
 * dropped). Facings and the RNG are taken before the call, as monsters.c's effect_hook does. The ridden mount
 * and a ridden or player-class caster are not sent: Effect_ApplyByKindAndSpawn hands RP and cast XP to the
 * rider (+264) of a 0x8000 caster. Each slot keeps a cast counter and its last COMP_FX casts in every message.
 * Receiver: each newly numbered cast from a message newer than the last applied one is cast on the puppet's
 * task with the sent facings and the sender's RNG (this PC's RNG put back after), not while the puppet is
 * hidden. A puppet has no player bit, so no RP is paid and no XP given here. Everything it spawns is a child of
 * the puppet's task (dies with it) and visual only:
 *   - companions_pair_filter (pvp.c's pair handler calls it before anything else) rejects every pair whose
 *     attacker volume's owner is a companion puppet or in its task subtree (puppet_depth): no damage, heal,
 *     knockback, status, push or friendly-fire hit from it, nothing recorded; and every pair whose target
 *     volume's owner is in that subtree (the local player's sword cannot hit a visual projectile).
 *     Target-side handlers (volume +0xA0, called by Hit_InvokePairHandlersAndRecordRecentHitId after +0x98)
 *     are not filtered: no combat code installs one (a scan of the lea + mov [reg+0A0h] stores finds only menu
 *     widgets; the same scan for +0x98 finds Combat_ResolveHit, the Slot90 / Slot166 hit handlers, ...).
 *   - kinds that act on other actors WITHOUT a hit volume are never replayed (fx_replayable): checked in IDA by
 *     a bounded walk over every kind handler, the magic-effect dispatch slots it starts, the action constructors
 *     and the ticks they install (names and g_playerActor reads flagged, each hit reviewed).
 * The real effect of the cast (damage to monsters, a heal of the owner's party) happens on the owner's PC and
 * reaches this PC through the monster and player streams. */

/* not replayed: the kinds whose g_effectKindSpawnTable (+0x4CE330) handler, or what it starts, acts outside
 * hit volumes (broadcasts and heals, summons, grabs, chained casts, g_playerActor readers): the list and the
 * reasons are in spellfx.h (sfx_kind_replayable) */
static int fx_replayable(uint16_t k) { return sfx_kind_replayable(k); }

/* Effect kind 79 (Effect_Kind79_Sfx2295_Disp34x5 +0xF5060, a five-way fan) reads actor +0x9E once at the
 * cast for its five directions. Water Laser is kind 8 (+0xF1E50): its beam task reads +0x9E every frame,
 * which puppet.c keeps equal to the streamed facing on a player puppet. */
static uint16_t fx_facing2(uint16_t kind, uint16_t face9c, uint16_t face9e)
{
    return kind == 79 ? face9c : face9e;
}

static int pfx_task_is_actor(uint8_t *t)
{
    uint8_t *a = t ? AT(uint8_t *, t, T_WORK) : NULL;
    return a && AT(uint8_t *, a, A_TASK) == t;
}

/* Direct effect children are stable to enumerate on both the sender and its replay puppet. */
static int pfx_children(uint8_t *parent, uint8_t *out[PFX_ROOT_CHILDREN])
{
    uint8_t *first, *t;
    int n = 0, guard = 0;
    if (!parent || !(first = AT(uint8_t *, parent, T_FIRST_CHILD))) return 0;
    t = first;
    do {
        if (n < PFX_ROOT_CHILDREN) out[n++] = t;
        t = AT(uint8_t *, t, T_CHILD_NEXT);
    } while (t && t != first && ++guard < 4096);
    return n;
}

static int pfx_child_was(uint8_t *t, uint8_t *const *old, int n)
{
    int i;
    for (i = 0; i < n; i++) if (old[i] == t) return 1;
    return 0;
}

static void pfx_roots_added(PfxRoot *roots, uint8_t *parent, uint8_t *const *old, int nold, uint8_t seq)
{
    uint8_t *children[PFX_ROOT_CHILDREN];
    int n, i, ordinal = 0, j;
    n = pfx_children(parent, children);
    for (i = 0; i < n; i++) {
        uint8_t *t = children[i];
        int free_slot = -1;
        if (!pfx_task_is_actor(t) || pfx_child_was(t, old, nold) || (AT(uint32_t, t, T_FLAGS) & TF_KILL)) continue;
        for (j = 0; j < PFX_ROOTS; j++) if (!roots[j].task) { free_slot = j; break; }
        if (free_slot >= 0) {
            roots[free_slot].parent = parent;
            roots[free_slot].task = t;
            roots[free_slot].cast_seq = seq;
            roots[free_slot].root = (uint8_t)ordinal;
            roots[free_slot].misses = 0;
            roots[free_slot].seen_su = 0;
            roots[free_slot].check_su = 0;
        }
        ordinal++;
    }
}

static int pfx_root_attached(const PfxRoot *r)
{
    uint8_t *children[PFX_ROOT_CHILDREN];
    int n, i;
    if (!r->parent || !r->task) return 0;
    n = pfx_children(r->parent, children);
    for (i = 0; i < n; i++) if (children[i] == r->task) return 1;
    return 0;
}

static void pfx_roots_prune(PfxRoot *roots)
{
    int i;
    for (i = 0; i < PFX_ROOTS; i++) if (roots[i].task && !pfx_root_attached(&roots[i])) memset(&roots[i], 0, sizeof roots[i]);
}

static int pfx_visual_actor(uint8_t *t, uint8_t castSeq, uint8_t root, uint8_t node, PlayerFxVisual *v)
{
    uint8_t *a, *n;
    if (!pfx_task_is_actor(t) || (AT(uint32_t, t, T_FLAGS) & TF_KILL)) return 0;
    a = AT(uint8_t *, t, T_WORK);
    memset(v, 0, sizeof *v);
    v->cast_seq = castSeq; v->root = root; v->node_flags = (uint8_t)(node << 1);
    v->x = AT(int32_t, a, A_X); v->y = AT(int32_t, a, A_Y);
    v->z = AT(int32_t, a, A_Z); v->depth = AT(int32_t, a, A_DEPTH);
    v->facing = AT(uint16_t, a, A_FACING);
    n = AT(uint8_t *, a, A_NODE);
    if (!n || !(AT(uint32_t, n, N_FLAGS) & 1)) v->node_flags |= 1;
    return 1;
}

/* Breadth-first task walk gives sender and receiver the same actor ordinal. */
static void pfx_visual_collect_root(const PfxRoot *r, PlayerFxVisualBlock *b)
{
    uint8_t *q[256];
    int head = 0, tail = 0, node = 0;
    if (!r->task || !pfx_root_attached(r)) return;
    q[tail++] = r->task;
    while (head < tail && b->count < PFX_VISUAL_MAX) {
        uint8_t *t = q[head++], *children[PFX_ROOT_CHILDREN];
        PlayerFxVisual v;
        int n, i;
        if (pfx_visual_actor(t, r->cast_seq, r->root, (uint8_t)node, &v)) {
            b->v[b->count++] = v;
            node++;
        }
        n = pfx_children(t, children);
        for (i = 0; i < n && tail < (int)(sizeof q / sizeof q[0]); i++) q[tail++] = children[i];
    }
}

static void pfx_visual_capture(PlayerFxVisualBlock *b)
{
    int i;
    memset(b, 0, sizeof *b);
    b->tick = (uint16_t)mp_tick();
    pfx_roots_prune(s_pfxRoots);
    for (i = 0; i < PFX_ROOTS && b->count < PFX_VISUAL_MAX; i++)
        if (s_pfxRoots[i].task) pfx_visual_collect_root(&s_pfxRoots[i], b);
}

/* How many task levels above a hit volume's owner the task of a companion puppet is (0 = the puppet owns
 * it), -1 = none. Every volume in the pool belongs to an actor (HitTask_RegisterChildTaskInChannels +0x243000
 * is called for combat volumes only by Actor_PostTickEnvironmentalAndStatusDamage +0xA0530), and everything a
 * replayed cast makes is in the puppet's task subtree: effect actors (status 0x100, Combat_ResolveHit's
 * projectile chain), the action tasks between them (not actors, which that chain does not cross) and their
 * children. So the task-parent walk (+0x58) catches what the projectile chain would miss. */
static int puppet_depth(const uint8_t *vol)
{
    int d = -1, i, k;
    __try {
        uint8_t *o = AT(uint8_t *, vol, HV_OWNER), *t = o ? AT(uint8_t *, o, A_TASK) : NULL;
        for (i = 0; t && i < 10 && d < 0; i++) {
            uint8_t *w = AT(uint8_t *, t, T_WORK);
            for (k = 0; k < MAX_ACT; k++) if (s_act[k].actor && s_act[k].actor == w) { d = i; break; }
            t = AT(uint8_t *, t, T_PARENT);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { d = -1; }
    return d;
}

/* v5: how many task levels above a hit volume's owner the task of a PLAYER puppet body is (0 = the body owns
 * it), -1 = none. A replayed player effect is a child of the body's task (MagicEffect_TriggerByDispatchIndex
 * +0xED210 and Action_TriggerAttacker +0xB55B0 allocate under the task they are given), as on the caster's PC. */
static int body_depth(const uint8_t *vol, uint8_t *const *bodies, int nb)
{
    int d = -1, i, k;
    __try {
        uint8_t *o = AT(uint8_t *, vol, HV_OWNER), *t = o ? AT(uint8_t *, o, A_TASK) : NULL;
        for (i = 0; t && i < 10 && d < 0; i++) {
            uint8_t *w = AT(uint8_t *, t, T_WORK);
            for (k = 0; k < nb; k++) if (bodies[k] == w) { d = i; break; }
            t = AT(uint8_t *, t, T_PARENT);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { d = -1; }
    return d;
}

int companions_pair_filter(void *av, void *bv)
{
    int i, any = 0;
    if (!s_ok || !av || !bv) return 0;
    for (i = 0; i < MAX_ACT && !any; i++) if (s_act[i].actor) any = 1;   /* no companion puppet: nothing to do */
    if (any) {
        if (puppet_depth((const uint8_t *)av) >= 0) return 1;   /* the attacker is the puppet's or in its subtree */
        if (puppet_depth((const uint8_t *)bv) > 0) return 1;    /* the target is in its subtree (not monsters.c's hurt volume) */
    }
    if (s_okPfx) {   /* v5: a player puppet's replayed effects (spellfx.h sfx_pair_rule) */
        uint8_t *bodies[PUPPET_MAX_PEERS];
        int nb = 0, da, db;
        for (i = 1; i <= PUPPET_MAX_PEERS; i++) if ((bodies[nb] = (uint8_t *)puppet_actor(i)) != NULL) nb++;
        da = body_depth((const uint8_t *)av, bodies, nb);
        db = body_depth((const uint8_t *)bv, bodies, nb);
        /* Player spell replicas are visuals. The caster's transform samples control their path and lifetime;
         * local hit pairs must not choose a different target or end the effect early. */
        if (da >= 1 || db >= 1) return 1;
    }
    return 0;
}

static void fx_push(int slot, const CompFx *f)
{
    if (slot < 0 || slot >= COMP_MAX) return;
    memmove(&s_fxRec[slot][1], &s_fxRec[slot][0], sizeof(CompFx) * (COMP_FX - 1));
    s_fxRec[slot][0] = *f;
    s_fxSeq[slot]++;
}

/* the CSLOT_PARTY* slot of a streamed actor whose casts are sent, or -1 */
static int fx_slot_of(const uint8_t *actor)
{
    uint8_t *own[COMP_MAX], *mount;
    int k;
    if (!s_ok || !actor || !world_ok()) return -1;
    own_actors(own, &mount);
    for (k = CSLOT_PARTY1; k <= CSLOT_PARTY2; k++)
        if (own[k] == actor && actor != mount && !(AT(uint32_t, actor, A_STATUS) & (SF_PLAYER | SF_RIDDEN))) return k;
    return -1;
}

/* v5, sender: one effect of this PC's player (numbered; the newest PFX_MAX ride in every message) */
static uint8_t pfx_push(uint8_t op, uint16_t id, int16_t level, const uint8_t *a, uint16_t f9c, uint16_t f9e, uint64_t rng, const int32_t pos[3])
{
    PlayerFx f;
    memset(&f, 0, sizeof f);
    f.op = op; f.id = id; f.level = level;
    f.cast_seq = (uint8_t)(s_pfxSeq + 1);
    f.pseq = puppet_capture_seq();   /* the state captured before this tick chain: the cast's moment */
    f.face9c = f9c; f.face9e = f9e;
    f.x = pos[0]; f.y = pos[1]; f.depth = pos[2];
    f.rng = rng;
    memmove(&s_pfxRec[1], &s_pfxRec[0], sizeof(PlayerFx) * (PFX_MAX - 1));
    s_pfxRec[0] = f;
    s_pfxSeq++;
    if (s_pfxLogTx < PFX_LOGS) {
        s_pfxLogTx++;
        mp_log("companions: my %s %u (level %d) goes out with the stream (state %u)", op == PFX_OP_EFFECT ? "effect kind" : "action",
               id, level, f.pseq);
    }
    (void)a;
    return s_pfxSeq;
}

static void heal_send(uint8_t *caster, uint16_t k, int16_t level);

static int64_t __fastcall op43_hook(void *animTask)
{
    uint8_t *t = (uint8_t *)animTask, *a = NULL, *op = NULL;
    uint8_t *oldKids[PFX_ROOT_CHILDREN];
    int oldN = 0;
    uint16_t kind0 = 0;
    int slot = -1, me = 0;
    int32_t arg = 0, pos[3] = {0, 0, 0};
    CompFx f;
    int64_t r;
    memset(&f, 0, sizeof f);
    __try {
        a = t ? AT(uint8_t *, t, 0x20) : NULL;
        op = t ? AT(uint8_t *, t, 0x18) : NULL;
        if (a && op && (slot = fx_slot_of(a)) < 0)   /* v5: or this PC's player (its spells, staff shots, rune abilities) */
            me = s_capPfx43 && world_ok() && a == party()[0];
        if (a && op && (slot >= 0 || me)) {
            arg = AT(int32_t, op, 4);
            f.face9c = AT(uint16_t, a, A_FACING);
            f.face9e = AT(uint16_t, a, A_FACING2);
            f.rng = RF4V(uint64_t, CMP_RVA_g_mmixRandomState);
            pos[0] = AT(int32_t, a, A_X); pos[1] = AT(int32_t, a, A_Y); pos[2] = AT(int32_t, a, A_DEPTH);
            kind0 = RF4V(uint16_t, CMP_RVA_g_currentEffectKind);
            RF4V(uint16_t, CMP_RVA_g_currentEffectKind) = COMP_FX_NONE;
            if (me) oldN = pfx_children(AT(uint8_t *, a, A_TASK), oldKids);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { slot = -1; me = 0; }
    r = ((AnimOpFn)RF4(CMP_RVA_AnimEvent_Op43))(animTask);
    if (slot >= 0 || me) {
        uint16_t k = RF4V(uint16_t, CMP_RVA_g_currentEffectKind);
        if (k == COMP_FX_NONE) RF4V(uint16_t, CMP_RVA_g_currentEffectKind) = kind0;   /* refused by a gate: nothing cast */
        else if (arg == 0 || arg == -1 || (uint32_t)arg == k) {
            f.kind = k;
            f.level = RF4V(int16_t, CMP_RVA_g_currentEffectLevel);
            if (slot >= 0) fx_push(slot, &f);
            else {
                uint8_t seq = pfx_push(PFX_OP_EFFECT, k, f.level, a, f.face9c, f.face9e, f.rng, pos);
                pfx_roots_added(s_pfxRoots, AT(uint8_t *, a, A_TASK), oldKids, oldN, seq);
            }
            /* partyheal: Cure / Cure All / Medi* of this player or a party companion reach the other players too */
            if (sfx_heal_reach(k)) __try { heal_send(a, k, f.level); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
    }
    return r;
}

/* v5, sender: op 42 of this PC's player's attack timeline (AnimEvent_Op42_TriggerActionAtActorPos +0xAC8B0:
 * Action_TriggerAttacker(actor task, operand, {x, y, depth}) at +0xAC90D, where monsters.c's action_hook sits
 * and passes the player through): the weapon-skill, charge and ex-move visuals (spellfx.h sfx_action_replayable).
 * Noted before the original runs (the facings and RNG it starts from). */
static int64_t __fastcall op42_hook(void *animTask)
{
    uint8_t *t = (uint8_t *)animTask, *a, *op;
    __try {
        a = t ? AT(uint8_t *, t, 0x20) : NULL;
        op = t ? AT(uint8_t *, t, 0x18) : NULL;
        if (s_ok && a && op && world_ok() && a == party()[0] && sfx_action_replayable(AT(uint16_t, op, 4))) {
            int32_t pos[3];
            pos[0] = AT(int32_t, a, A_X); pos[1] = AT(int32_t, a, A_Y); pos[2] = AT(int32_t, a, A_DEPTH);
            pfx_push(PFX_OP_ACTION, AT(uint16_t, op, 4), 0, a, AT(uint16_t, a, A_FACING), AT(uint16_t, a, A_FACING2),
                     RF4V(uint64_t, CMP_RVA_g_mmixRandomState), pos);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return ((AnimOpFn)RF4(CMP_RVA_AnimEvent_Op42))(animTask);
}

/* v5, sender: Effect_ApplyByKindAndSpawn called straight from the player's state code instead of op 43: the
 * fishing cast's splash (Player_TickFishingCast_WaitRecoveryThenSpawnLure, E8 at +0x174534: kind 99 at clip frame
 * 25). Recorded as op43_hook records a cast (the sentinel in g_currentEffectKind tells a cast from a refusal) and
 * replayed on the puppet the same way. */
static void __fastcall direct_cast_hook(void *task, uint16_t kind, int16_t level)
{
    uint8_t *a = NULL, *oldKids[PFX_ROOT_CHILDREN];
    int oldN = 0, me = 0;
    uint16_t kind0 = 0, f9c = 0, f9e = 0;
    uint64_t rng = 0;
    int32_t pos[3] = {0, 0, 0};
    __try {
        a = task ? AT(uint8_t *, task, T_WORK) : NULL;
        me = s_ok && s_capPfx43 && a && world_ok() && a == party()[0] && sfx_kind_replayable(kind);
        if (me) {
            f9c = AT(uint16_t, a, A_FACING);
            f9e = AT(uint16_t, a, A_FACING2);
            rng = RF4V(uint64_t, CMP_RVA_g_mmixRandomState);
            pos[0] = AT(int32_t, a, A_X); pos[1] = AT(int32_t, a, A_Y); pos[2] = AT(int32_t, a, A_DEPTH);
            kind0 = RF4V(uint16_t, CMP_RVA_g_currentEffectKind);
            RF4V(uint16_t, CMP_RVA_g_currentEffectKind) = COMP_FX_NONE;
            oldN = pfx_children(AT(uint8_t *, a, A_TASK), oldKids);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { me = 0; }
    ((EffectFn)RF4(CMP_RVA_Effect_ApplyByKindAndSpawn))(task, kind, level);
    if (me) __try {
        uint16_t k = RF4V(uint16_t, CMP_RVA_g_currentEffectKind);
        if (k == COMP_FX_NONE) RF4V(uint16_t, CMP_RVA_g_currentEffectKind) = kind0;   /* refused by a gate: nothing cast */
        else if (k == kind) {
            uint8_t seq = pfx_push(PFX_OP_EFFECT, k, RF4V(int16_t, CMP_RVA_g_currentEffectLevel), a, f9c, f9e, rng, pos);
            pfx_roots_added(s_pfxRoots, AT(uint8_t *, a, A_TASK), oldKids, oldN, seq);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
static const uint32_t k_directCastSites[] = {
    0x174534,   /* Player_TickFishingCast_WaitRecoveryThenSpawnLure: kind 99, the cast's splash */
};

/* v5, receiver: MagicEffect_TriggerByDispatchIndex(target's task, slot, payload) with the target's stats block
 * (+0x130) hidden for the call: the contact branch of EffectTask_BindDescriptorAndApply (+0xED450, slot 14's
 * heal and its number) needs it and is skipped without it, the bursts are drawn */
static void dispatch_quiet(uint8_t *target, uint16_t slot, void *payload)
{
    uint8_t *task = AT(uint8_t *, target, A_TASK), *stats = AT(uint8_t *, target, A_STATS);
    if (!task || task_killed(target)) return;
    AT(uint8_t *, target, A_STATS) = NULL;
    __try { ((DispatchFn)RF4(CMP_RVA_MagicEffect_TriggerByDispatchIndex))(task, slot, payload); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    AT(uint8_t *, target, A_STATS) = stats;
}

/* v5, receiver: a healing spell's caster-side visuals (spellfx.h sfx_party_kind) on the puppet and on that
 * player's party companion puppets here, as Cure / Cure All / Master Cure / Medi* draw them on the caster's
 * PC. The heal itself is the caster's (its party only). */
static void pfx_party(int peer, uint8_t *a, const SfxParty *P)
{
    uint8_t pl[112];
    int k;
    memset(pl, 0, sizeof pl);
    memcpy(pl, a + A_X, 8);
    memcpy(pl + 8, a + A_DEPTH, 4);
    AT(int32_t, pl, 24) = P->w24;
    ((SfxFn)RF4(CMP_RVA_Sfx_PlayAtWorldPos))(P->sound, AT(int32_t, a, A_X), AT(int32_t, a, A_Y), 1.0f);
    dispatch_quiet(a, P->slot, pl);
    if (!P->companions) return;
    for (k = CSLOT_PARTY1; k <= CSLOT_PARTY2; k++) {
        uint8_t *c = (uint8_t *)companions_actor(peer, k);
        const Act *e = c ? act_of(c) : NULL;
        if (!c || !e || e->hide) continue;
        if (P->nearOnly && sfx_oct_dist(AT(int32_t, a, A_X) - AT(int32_t, c, A_X), AT(int32_t, a, A_Y) - AT(int32_t, c, A_Y)) >= SFX_NEAR_Q12) continue;
        if (P->soundEach) ((SfxFn)RF4(CMP_RVA_Sfx_PlayAtWorldPos))(P->sound, AT(int32_t, c, A_X), AT(int32_t, c, A_Y), 1.0f);
        if (P->srcAt40) AT(uint8_t *, pl, 40) = a;
        dispatch_quiet(c, P->slot, pl);
    }
}

/* ---------------------------------------------------------------- healing other players (partyheal)
 * The game's healing spells act on g_playerActor only (spellfx.h "healing other players"), so another player is
 * never healed or cured by them. Caster: right after the cast (op43_hook, g_currentEffectKind / Level still those
 * of the cast) heal_send applies the spell's own reach to every other player's puppet and to the puppets of its
 * party companions here, computes the HP change the game gives a party member (sfx_heal_amount: the row of the
 * kind in rf3ParamMagic, the caster's INT and skill 12 or MAT, g_effectLevelDamageTable), draws on each reached
 * puppet what the game draws on a party member (the sound for Medi*, slot 14 / 15 with the stats hidden: bursts
 * only, nothing changes here) and queues one PartyHeal per player (mp.c: M_PVP_HEAL, reliable, through the
 * host). Target: heal_run applies it once (serial), only in the field on the caster's room with no scene here,
 * to each reached actor of its own party that is not fainted (task tick Player_DeathTickCallback: the party loops
 * test only the caster for it, the receiver keeps a fainted player out; a KO'd companion at HP 0 is healed as by
 * the game, it has no such tick): the sound for Medi*, the kind's slot with the stats hidden
 * (slot 14's bursts; slot 15's MagicCureTask_Tick +0x103230 then clears the conditions after 60 frames by kind
 * and level, as on a party member), and for Cure / Cure All Actor_DecrementHP(actor, amount) and
 * DamageNumber_SpawnWithStyle (+0xB5790) as the contact branch of EffectTask_BindDescriptorAndApply does
 * (+0xED6EC..+0xED72C). The number over this PC's player is recorded by pvp.c for everyone (M_PVP_NUMBERS),
 * the new HP and conditions reach them through M_VITALS. Friendly fire plays no part. */

/* a target whose task ticks Player_DeathTickCallback (a fainted player, warping home) is not healed */
static int heal_target_ok(uint8_t *t)
{
    uint8_t *task;
    if (!t || task_killed(t) || !(task = AT(uint8_t *, t, A_TASK)) || !AT(uint8_t *, t, A_STATS)) return 0;
    return AT(void *, task, T_TICK) != RF4(CMP_RVA_Player_DeathTickCallback);
}

/* the visual the kind handler gives a party member, on `t` (a puppet on the caster's PC, or the target's own
 * actor): the sound again at it for Medi*, then the slot with t's stats hidden (dispatch_quiet). The cast's
 * g_currentEffectKind / Level must be set (MagicEffect_TriggerByDispatchIndex stores the kind at the task's
 * +8, the Medi task reads it and the level +580 when it cures). */
static void heal_visual(uint8_t *t, const SfxParty *P, uint8_t *caster)
{
    uint8_t pl[112];
    memset(pl, 0, sizeof pl);
    memcpy(pl, t + A_X, 8);
    memcpy(pl + 8, t + A_DEPTH, 4);
    AT(int32_t, pl, 24) = P->w24;
    if (P->srcAt40) AT(uint8_t *, pl, 40) = caster;
    if (P->soundEach) ((SfxFn)RF4(CMP_RVA_Sfx_PlayAtWorldPos))(P->sound, AT(int32_t, t, A_X), AT(int32_t, t, A_Y), 1.0f);
    dispatch_quiet(t, P->slot, pl);
}

/* caster: the cast of kind k (level) by `caster` (this PC's player or a party companion) */
static void heal_send(uint8_t *caster, uint16_t k, int16_t level)
{
    int reach = sfx_heal_reach(k), how, peer, j;
    SfxParty P;
    SfxMagicRow row;
    SfxCaster c;
    int16_t tbl[11];
    int32_t amount = 0, pct = 0;
    uint8_t *data, *st, *sk;
    if (!s_okHeal || !reach || !sfx_party_kind(k, &P) || !caster || !(st = AT(uint8_t *, caster, A_STATS))) return;
    for (peer = 1; peer <= PUPPET_MAX_PEERS && !puppet_actor(peer); peer++) {}
    if (peer > PUPPET_MAX_PEERS) return;   /* nobody else here */
    if (!(data = ((GetDataFn)RF4(CMP_RVA_nsFileArchive_GetData))(CMP_ARC_rf3ParamMagic))) {
        if (!s_healNoData++) mp_log("companions: rf3ParamMagic not loaded; a heal for the other players is skipped");
        return;
    }
    data += 28 + 148 * (uint32_t)k;
    row.base = AT(int32_t, data, 32);
    row.pct = AT(int32_t, data, 36);
    row.scale = AT(int32_t, data, 40);
    sk = AT(uint8_t *, caster, A_SKILLS);
    c.player = (AT(uint32_t, caster, A_STATUS) & SF_PLAYER) != 0;
    c.skills = sk != NULL;
    c.skill12 = sk ? AT(uint16_t, sk, 12 * 8) : 0;
    c.intel = AT(int32_t, st, S_INT);
    c.mat = AT(int32_t, st, S_MAT);
    memcpy(tbl, RF4(CMP_RVA_g_effectLevelDamageTable), sizeof tbl);
    how = sfx_heal_amount(k, &row, &c, (uint16_t)level, tbl, &amount, &pct);
    for (peer = 1; peer <= PUPPET_MAX_PEERS; peer++) {
        uint8_t *body = (uint8_t *)puppet_actor(peer);
        int fl = puppet_flags(peer);
        MsgPartyHeal m;
        if (!body || fl < 0 || !(fl & PST_IN_FIELD) || (fl & (PST_BUSY | PST_HIDDEN))) continue;
        memset(&m, 0, sizeof m);
        if (sfx_heal_in_reach(reach, AT(int32_t, caster, A_X) - AT(int32_t, body, A_X), AT(int32_t, caster, A_Y) - AT(int32_t, body, A_Y))) {
            m.h.targets |= PHT_PLAYER;
            heal_visual(body, &P, caster);
        }
        for (j = CSLOT_PARTY1; j <= CSLOT_PARTY2; j++) {
            uint8_t *cp = (uint8_t *)companions_actor(peer, j);
            const Act *e = cp ? act_of(cp) : NULL;
            if (!cp || !e || e->hide) continue;
            if (!sfx_heal_in_reach(reach, AT(int32_t, caster, A_X) - AT(int32_t, cp, A_X), AT(int32_t, caster, A_Y) - AT(int32_t, cp, A_Y))) continue;
            m.h.targets |= j == CSLOT_PARTY1 ? PHT_PARTY1 : PHT_PARTY2;
            m.h.comp_char[j] = (uint16_t)AT(uint32_t, cp, A_CHAR);
            heal_visual(cp, &P, caster);
        }
        if (!m.h.targets) continue;
        m.to = (uint8_t)peer;
        m.h.version = PHEAL_VER;
        m.h.kind = k;
        m.h.level = level;
        m.h.room = room_id();
        m.h.serial = ++s_healSerial;
        m.h.amount = how == 1 ? amount : 0;
        m.h.pct_q12 = how == 2 ? pct : 0;
        if (s_healOutN == HEALQ) { memmove(&s_healOut[0], &s_healOut[1], sizeof s_healOut[0] * (HEALQ - 1)); s_healOutN--; }
        s_healOut[s_healOutN++] = m;
        if (s_healLogTx < PFX_LOGS) {
            s_healLogTx++;
            mp_log("companions: my %s's effect kind %u (level %d) reaches player slot %d (targets 0x%X, HP %d%s), heal %u goes out",
                   c.player ? "player" : "companion", k, level, peer, m.h.targets, m.h.amount, m.h.pct_q12 ? " + share" : "", m.h.serial);
        }
    }
}

int companions_take_heal(MsgPartyHeal *out)
{
    if (!s_healOutN || !out) return 0;
    *out = s_healOut[0];
    memmove(&s_healOut[0], &s_healOut[1], sizeof s_healOut[0] * (HEALQ - 1));
    s_healOutN--;
    return 1;
}

/* a third player's PC: another player's heal reached a third one (the host sends everyone a copy): the green
 * bursts on the healed puppet and its companion puppets here, visual only (the heal is the target's PC's) */
void companions_heal_visual(int from, int to, const PartyHeal *h)
{
    SfxParty P;
    uint8_t *caster, *t;
    int j;
    if (!s_okHeal || !h || h->version != PHEAL_VER || h->room != room_id() || !sfx_party_kind(h->kind, &P)) return;
    __try {
        t = (uint8_t *)puppet_actor(to);
        caster = (uint8_t *)puppet_actor(from);
        if (!caster) caster = t;
        if ((h->targets & PHT_PLAYER) && t) heal_visual(t, &P, caster);
        for (j = CSLOT_PARTY1; j <= CSLOT_PARTY2; j++) {
            uint8_t *cp;
            const Act *e;
            if (!(h->targets & (j == CSLOT_PARTY1 ? PHT_PARTY1 : PHT_PARTY2))) continue;
            if (!(cp = (uint8_t *)companions_actor(to, j)) || !(e = act_of(cp)) || e->hide) continue;
            heal_visual(cp, &P, caster ? caster : cp);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void companions_apply_heal(int from, const PartyHeal *h)
{
    if (!s_ok || !h || from < 1 || from > PUPPET_MAX_PEERS) return;
    if (s_healInN == HEALQ) { memmove(&s_healIn[0], &s_healIn[1], sizeof s_healIn[0] * (HEALQ - 1)); s_healInN--; }
    s_healIn[s_healInN].from = from;
    s_healIn[s_healInN].h = *h;
    s_healInN++;
}

/* target: one reached actor of this PC's party */
static int32_t heal_one(uint8_t *t, int isMe, const SfxParty *P, const PartyHeal *h)
{
    uint8_t *st = AT(uint8_t *, t, A_STATS);
    int32_t amt = h->pct_q12 ? sfx_heal_share(AT(uint32_t, st, S_HP_MAX), h->pct_q12) : h->amount, hp0 = AT(int32_t, st, 0);
    heal_visual(t, P, NULL);
    if (amt && AT(uint8_t *, t, A_STATS) == st) {
        int32_t v = amt < -99999 ? -99999 : amt > 99999 ? 99999 : amt;   /* the clamp at +0xED6F7 */
        ((DecHpFn)RF4(CMP_RVA_Actor_DecrementHP))(t, amt);
        if (isMe) pvp_numbers_begin(t);
        ((NumStyleFn)RF4(CMP_RVA_DamageNumber_SpawnWithStyle))(t, v, AT(int32_t, t, A_X),
            AT(int32_t, t, A_Y) - ((int32_t)(AT(uint16_t, t, A_HEAD_H) & 0xFFFE) << 11), 0);
        if (isMe) pvp_numbers_end();
    }
    return AT(int32_t, st, 0) - hp0;
}

static void heal_run(void)
{
    int i, k, n = s_healInN;
    s_healInN = 0;
    for (i = 0; i < n; i++) {
        const PartyHeal *h = &s_healIn[i].h;
        Peer *p = &s_peer[s_healIn[i].from];
        SfxParty P;
        uint8_t **pa = party(), *me = pa[0];
        const char *why = NULL;
        int done = 0;
        int32_t got = 0;
        uint16_t kind0 = RF4V(uint16_t, CMP_RVA_g_currentEffectKind);
        int16_t lvl0 = RF4V(int16_t, CMP_RVA_g_currentEffectLevel);
        if (h->version != PHEAL_VER || !sfx_heal_reach(h->kind) || !sfx_party_kind(h->kind, &P)) why = "not a healing spell";
        else if (!sfx_heal_new(&p->healInit, &p->healLast, h->serial)) why = "already applied";
        else if (!s_okHeal) why = "heals off here";
        else if (!field_ok() || scene_on() || !me) why = "not in the field";
        else if (h->room != room_id()) why = "another place";
        if (!why) {
            RF4V(uint16_t, CMP_RVA_g_currentEffectKind) = h->kind;
            RF4V(int16_t, CMP_RVA_g_currentEffectLevel) = h->level;
            __try {
                if ((h->targets & PHT_PLAYER) && heal_target_ok(me)) { got = heal_one(me, 1, &P, h); done |= PHT_PLAYER; }
                for (k = 1; k <= 2; k++) {
                    uint8_t *c = pa[k];
                    if (!(h->targets & (k == 1 ? PHT_PARTY1 : PHT_PARTY2)) || !c || c == me || !heal_target_ok(c)) continue;
                    if ((uint16_t)AT(uint32_t, c, A_CHAR) != h->comp_char[k - 1]) continue;   /* another companion now */
                    heal_one(c, 0, &P, h);
                    done |= k == 1 ? PHT_PARTY1 : PHT_PARTY2;
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) { why = "fault"; }
            RF4V(uint16_t, CMP_RVA_g_currentEffectKind) = kind0;
            RF4V(int16_t, CMP_RVA_g_currentEffectLevel) = lvl0;
            if (!why && !done) why = "fainted or companion gone";
        }
        if (s_healLogRx < PFX_LOGS) {
            s_healLogRx++;
            if (why) mp_log("companions: heal %u from player slot %d (effect kind %u) not applied (%s)", h->serial, s_healIn[i].from, h->kind, why);
            else mp_log("companions: heal %u from player slot %d (effect kind %u, level %d) applied to 0x%X of 0x%X (my HP %+d)",
                        h->serial, s_healIn[i].from, h->kind, h->level, done, h->targets, got);
        }
    }
}

/* v5, receiver: cast one of a player's effects on its puppet `a`. Effect kinds call the kind's
 * g_effectKindSpawnTable entry directly, as Effect_ApplyByKindAndSpawn does once its gates passed (they passed
 * on the caster's PC; its RP payment and cast XP are the caster's and never run here, and the puppet keeps its
 * player bit, so the handlers take the same branches as on the caster's PC). For the call the puppet stands
 * where the caster stood, with its facings, the sender's RNG and the cast's g_currentEffectKind / Level; all of
 * it, this PC's RNG, the puppet's HP and its ActorInner action word (the light spells set 0x800 in a player
 * caster's) are put back after. What it spawns is a child of the puppet's task: it dies with the body, and
 * companions_pair_filter keeps it from hitting anything. */
static void pfx_cast(int peer, uint8_t *a, const PlayerFx *f)
{
    uint8_t *task, *stats, *inner;
    uint8_t *oldKids[PFX_ROOT_CHILDREN];
    int32_t pos[3], hp = 0;
    uint16_t f9c, f9e, iw = 0, kind0;
    int16_t lvl0;
    uint64_t rng;
    SfxParty party;
    int isParty = 0, oldN = 0;
    KindFn h = NULL;
    if (!a || task_killed(a) || !(task = AT(uint8_t *, a, A_TASK))) return;
    if (f->op == PFX_OP_EFFECT) {
        if (f->id >= SFX_EFFECT_KINDS) return;
        isParty = sfx_party_kind(f->id, &party);
        if (!isParty) {
            if (!sfx_kind_replayable(f->id)) return;
            if (!(h = RF4V(KindFn, CMP_RVA_g_effectKindSpawnTable + 8u * f->id))) return;
        }
    } else if (f->op != PFX_OP_ACTION || !sfx_action_replayable(f->id)) return;
    memcpy(pos, a + A_X, 8);
    pos[2] = AT(int32_t, a, A_DEPTH);
    f9c = AT(uint16_t, a, A_FACING);
    f9e = AT(uint16_t, a, A_FACING2);
    rng = RF4V(uint64_t, CMP_RVA_g_mmixRandomState);
    kind0 = RF4V(uint16_t, CMP_RVA_g_currentEffectKind);
    lvl0 = RF4V(int16_t, CMP_RVA_g_currentEffectLevel);
    if ((stats = AT(uint8_t *, a, A_STATS)) != NULL) hp = AT(int32_t, stats, 0);
    if ((inner = AT(uint8_t *, a, A_INNER)) != NULL) iw = AT(uint16_t, inner, I_ACTION_WORD);
    if (f->op == PFX_OP_EFFECT && !isParty) oldN = pfx_children(task, oldKids);
    __try {
        AT(int32_t, a, A_X) = f->x;
        AT(int32_t, a, A_Y) = f->y;
        AT(int32_t, a, A_DEPTH) = f->depth;
        AT(uint16_t, a, A_FACING) = f->face9c;
        AT(uint16_t, a, A_FACING2) = fx_facing2(f->id, f->face9c, f->face9e);
        RF4V(uint64_t, CMP_RVA_g_mmixRandomState) = f->rng;
        if (f->op == PFX_OP_EFFECT) {
            RF4V(int16_t, CMP_RVA_g_currentEffectLevel) = f->level;
            RF4V(uint16_t, CMP_RVA_g_currentEffectKind) = f->id;
            if (isParty) pfx_party(peer, a, &party);
            else {
                h(task, a);
                pfx_roots_added(s_peer[peer].pfxRoots, task, oldKids, oldN, f->cast_seq);
            }
        } else {
            /* op 42's payload: x, y (+0x58), depth (+0x60), byte +20 bit 0 */
            uint8_t pl[112];
            memset(pl, 0, sizeof pl);
            memcpy(pl, a + A_X, 8);
            memcpy(pl + 8, a + A_DEPTH, 4);
            pl[20] |= 1;
            ((TriggerFn)RF4(CMP_RVA_Action_TriggerAttacker))(task, f->id, pl);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    RF4V(uint64_t, CMP_RVA_g_mmixRandomState) = rng;
    RF4V(uint16_t, CMP_RVA_g_currentEffectKind) = kind0;
    RF4V(int16_t, CMP_RVA_g_currentEffectLevel) = lvl0;
    AT(int32_t, a, A_X) = pos[0];
    AT(int32_t, a, A_Y) = pos[1];
    AT(int32_t, a, A_DEPTH) = pos[2];
    AT(uint16_t, a, A_FACING) = f9c;
    AT(uint16_t, a, A_FACING2) = f9e;
    if (stats && AT(uint8_t *, a, A_STATS) == stats) AT(int32_t, stats, 0) = hp;
    if (inner && AT(uint8_t *, a, A_INNER) == inner) AT(uint16_t, inner, I_ACTION_WORD) = iw;
    if (s_pfxLogRx < PFX_LOGS) {
        s_pfxLogRx++;
        mp_log("companions: player %d's %s %u (level %d) cast on its puppet%s", peer, f->op == PFX_OP_EFFECT ? "effect kind" : "action",
               f->id, f->level, isParty ? " (healing visuals)" : "");
    }
}

/* v5, receiver: the new casts of a message (newest message only), queued oldest first */
static void pfx_receive(Peer *p, const PlayerFxBlock *b, int32_t dx_q12)
{
    int n = sfx_new_casts(&p->pfxInit, &p->pfxSeq, b->seq, PFX_MAX), i;
    for (i = n - 1; i >= 0; i--) {
        const PlayerFx *f = &b->fx[i];
        if (!f->op) continue;
        if (p->pfxN >= PFXQ) { memmove(&p->pfxQ[0], &p->pfxQ[1], sizeof p->pfxQ[0] * (PFXQ - 1)); p->pfxN--; }
        p->pfxQ[p->pfxN].f = *f;
        p->pfxQ[p->pfxN].f.x += dx_q12;
        p->pfxQ[p->pfxN].at = s_tick;
        p->pfxN++;
    }
}

static void pfx_visual_receive(Peer *p, const PlayerFxVisualBlock *b, uint32_t su, int32_t dx_q12)
{
    int i;
    if (!p || !b || b->count > PFX_VISUAL_MAX) return;
    {
        PlayerFxVisualBlock adjusted = *b;
        for (i = 0; i < adjusted.count; i++) adjusted.v[i].x += dx_q12;
        if (!p->pfxVisualHave) {
            p->pfxVisualPrev = adjusted;
            p->pfxVisualPrevSu = su;
            p->pfxVisualHave = 1;
        } else {
            p->pfxVisualPrev = p->pfxVisualNow;
            p->pfxVisualPrevSu = p->pfxVisualNowSu;
        }
        p->pfxVisualNow = adjusted;
        p->pfxVisualNowSu = su;
    }
}

/* v5, receiver: cast what is due (spellfx.h sfx_due), keep what waits, drop the rest */
static void pfx_run(int peer, Peer *p)
{
    int i, j = 0;
    for (i = 0; i < p->pfxN; i++) {
        double past = 0;
        void *body = NULL;
        int vis = s_okPfx && puppet_fx_clock(peer, p->pfxQ[i].f.pseq, &past, &body);
        int r = sfx_due(vis, past, s_tick - p->pfxQ[i].at);
        if (r == SFX_WAIT) { p->pfxQ[j++] = p->pfxQ[i]; continue; }
        if (r == SFX_CAST) __try { pfx_cast(peer, (uint8_t *)body, &p->pfxQ[i].f); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    p->pfxN = j;
}

static const PlayerFxVisual *pfx_visual_find(const PlayerFxVisualBlock *b, uint8_t cast, uint8_t root, uint8_t node)
{
    int i;
    if (!b || b->count > PFX_VISUAL_MAX) return NULL;
    for (i = 0; i < b->count; i++)
        if (b->v[i].cast_seq == cast && b->v[i].root == root && (b->v[i].node_flags >> 1) == node) return &b->v[i];
    return NULL;
}

static int pfx_visual_sample(Peer *p, const PfxRoot *r, uint8_t node, double at, PlayerFxVisual *out)
{
    const PlayerFxVisual *a, *b;
    double t = 1.0, den;
    a = pfx_visual_find(&p->pfxVisualPrev, r->cast_seq, r->root, node);
    b = pfx_visual_find(&p->pfxVisualNow, r->cast_seq, r->root, node);
    if (!a && !b) return 0;
    if (!a) { *out = *b; return 1; }
    if (!b) { *out = *a; return 1; }
    den = (double)p->pfxVisualNowSu - p->pfxVisualPrevSu;
    if (den > 0.0) t = (at - p->pfxVisualPrevSu) / den;
    if (t < 0.0) t = 0.0; else if (t > 1.0) t = 1.0;
    *out = *b;
    out->x = a->x + (int32_t)((b->x - (int64_t)a->x) * t);
    out->y = a->y + (int32_t)((b->y - (int64_t)a->y) * t);
    out->z = a->z + (int32_t)((b->z - (int64_t)a->z) * t);
    out->depth = a->depth + (int32_t)((b->depth - (int64_t)a->depth) * t);
    out->facing = (uint16_t)(a->facing + (int32_t)((int16_t)(b->facing - a->facing) * t));
    return 1;
}

typedef void (__fastcall *PfxPostFn)(void *actor);

static PfxRoot *pfx_root_find(Peer *p, uint8_t cast, uint8_t root)
{
    int i;
    for (i = 0; i < PFX_ROOTS; i++)
        if (p->pfxRoots[i].task && p->pfxRoots[i].cast_seq == cast && p->pfxRoots[i].root == root) return &p->pfxRoots[i];
    return NULL;
}

static PfxHook *pfx_hook_find(uint8_t *task)
{
    int i;
    for (i = 0; i < PFX_HOOKS; i++) if (s_pfxHooks[i].task == task) return &s_pfxHooks[i];
    return NULL;
}

/* The game moves effect actors in their tick. Apply the caster's sample in post-tick, immediately before
 * the effect's normal post-tick syncs the scene node, so the rendered node uses the sampled transform. */
static void __fastcall pfx_visual_posttick(void *actor)
{
    uint8_t *a = (uint8_t *)actor, *task = a ? AT(uint8_t *, a, A_TASK) : NULL;
    PfxHook *h = task ? pfx_hook_find(task) : NULL;
    void *post = h ? h->post : NULL;
    if (h && h->peer >= 1 && h->peer <= PUPPET_MAX_PEERS) {
        Peer *p = &s_peer[h->peer];
        PfxRoot *r = pfx_root_find(p, h->cast_seq, h->root);
        PlayerFxVisual v;
        double at = p->playValid ? p->play : p->pfxVisualNowSu;
        if (r && pfx_visual_sample(p, r, h->node, at, &v)) {
            AT(int32_t, a, A_X) = v.x;
            AT(int32_t, a, A_Y) = v.y;
            AT(int32_t, a, A_Z) = v.z;
            AT(int32_t, a, A_DEPTH) = v.depth;
            AT(uint16_t, a, A_FACING) = v.facing;
            if (AT(uint8_t *, a, A_NODE)) {
                uint8_t *scene = AT(uint8_t *, a, A_NODE);
                if (v.node_flags & 1) AT(uint32_t, scene, N_FLAGS) |= 1;
                else AT(uint32_t, scene, N_FLAGS) &= ~1u;
            }
        }
    }
    if (post && post != (void *)pfx_visual_posttick) ((PfxPostFn)post)(actor);
}

static void pfx_hook_task(uint8_t *task, uint8_t peer, uint8_t cast, uint8_t root, uint8_t node)
{
    PfxHook *h = pfx_hook_find(task);
    int i;
    if (!h) {
        for (i = 0; i < PFX_HOOKS; i++) if (!s_pfxHooks[i].task) { h = &s_pfxHooks[i]; break; }
        if (!h) return;
        h->task = task;
        h->post = AT(void *, task, T_POST_TICK);
    }
    h->peer = peer; h->cast_seq = cast; h->root = root; h->node = node; h->seen = s_tick;
    AT(void *, task, T_POST_TICK) = (void *)pfx_visual_posttick;
}

static void pfx_hooks_prune(void)
{
    int i;
    for (i = 0; i < PFX_HOOKS; i++) if (s_pfxHooks[i].task && s_pfxHooks[i].seen != s_tick) {
        uint8_t *task = s_pfxHooks[i].task;
        __try {
            if (AT(void *, task, T_POST_TICK) == (void *)pfx_visual_posttick)
                AT(void *, task, T_POST_TICK) = s_pfxHooks[i].post;
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        memset(&s_pfxHooks[i], 0, sizeof s_pfxHooks[i]);
    }
}

static void pfx_hooks_clear(int peer)
{
    int i;
    for (i = 0; i < PFX_HOOKS; i++) if (s_pfxHooks[i].task && (!peer || s_pfxHooks[i].peer == peer)) {
        uint8_t *task = s_pfxHooks[i].task;
        __try {
            if (AT(void *, task, T_POST_TICK) == (void *)pfx_visual_posttick)
                AT(void *, task, T_POST_TICK) = s_pfxHooks[i].post;
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        memset(&s_pfxHooks[i], 0, sizeof s_pfxHooks[i]);
    }
}

static void pfx_hook_root(Peer *p, int peer, const PfxRoot *r)
{
    uint8_t *q[256];
    int head = 0, tail = 0, node = 0;
    q[tail++] = r->task;
    while (head < tail) {
        uint8_t *t = q[head++], *children[PFX_ROOT_CHILDREN];
        PlayerFxVisual v;
        int n, i;
        if (pfx_visual_actor(t, r->cast_seq, r->root, (uint8_t)node, &v)) {
            pfx_hook_task(t, (uint8_t)peer, r->cast_seq, r->root, (uint8_t)node);
            node++;
        }
        n = pfx_children(t, children);
        for (i = 0; i < n && tail < (int)(sizeof q / sizeof q[0]); i++) q[tail++] = children[i];
    }
    (void)p;
}

static int pfx_visual_has_root(const PlayerFxVisualBlock *b, const PfxRoot *r)
{
    int i;
    if (!b || b->count > PFX_VISUAL_MAX) return 0;
    for (i = 0; i < b->count; i++) if (b->v[i].cast_seq == r->cast_seq && b->v[i].root == r->root) return 1;
    return 0;
}

static void pfx_visual_apply_root(Peer *p, int peer, PfxRoot *r)
{
    if (!r->task || !pfx_root_attached(r)) { memset(r, 0, sizeof *r); return; }
    if (r->check_su != p->pfxVisualNowSu) {
        r->check_su = p->pfxVisualNowSu;
        if (pfx_visual_has_root(&p->pfxVisualNow, r)) { r->misses = 0; r->seen_su = p->pfxVisualNowSu; }
        else if (r->misses < 255) r->misses++;
    }
    if (r->misses >= 3) {
        AT(uint32_t, r->task, T_FLAGS) |= TF_KILL;
        memset(r, 0, sizeof *r);
        return;
    }
    pfx_hook_root(p, peer, r);
}

static void pfx_visual_apply(Peer *p)
{
    int i;
    if (!p->pfxVisualHave) return;
    pfx_roots_prune(p->pfxRoots);
    for (i = 0; i < PFX_ROOTS; i++) if (p->pfxRoots[i].task) pfx_visual_apply_root(p, (int)(p - s_peer), &p->pfxRoots[i]);
}

/* Receiver: the casts of a sampled message that the puppet has not replayed yet. */
static void apply_fx(Act *e, uint8_t *a, const CompState *s, uint32_t su)
{
    uint8_t d, *task, *stats;
    int i, n;
    if (!s_okFx) return;
    if (!e->fxInit) { e->fxInit = 1; e->fxSeq = s->fx_seq; e->fxSu = su; return; }   /* old casts: not replayed */
    if (su <= e->fxSu) return;   /* the drift correction stepped back to an older message */
    e->fxSu = su;
    d = (uint8_t)(s->fx_seq - e->fxSeq);
    if (!d || d >= 128) return;
    e->fxSeq = s->fx_seq;
    if (e->hide || e->dying || (s->flags & CSF_MOUNT) || task_killed(a) || !(task = AT(uint8_t *, a, A_TASK))) return;
    if (AT(uint32_t, a, A_STATUS) & (SF_PLAYER | SF_RIDDEN)) return;
    n = d < COMP_FX ? d : COMP_FX;
    for (i = n - 1; i >= 0; i--) {   /* oldest first */
        const CompFx *f = &s->fx[i];
        uint16_t f9c = AT(uint16_t, a, A_FACING), f9e = AT(uint16_t, a, A_FACING2);
        uint64_t rng;
        int32_t hp = 0;
        if (f->kind == COMP_FX_NONE || !fx_replayable(f->kind)) continue;
        rng = RF4V(uint64_t, CMP_RVA_g_mmixRandomState);
        if ((stats = AT(uint8_t *, a, A_STATS)) != NULL) hp = AT(int32_t, stats, 0);
        __try {
            AT(uint16_t, a, A_FACING) = f->face9c;
            AT(uint16_t, a, A_FACING2) = fx_facing2(f->kind, f->face9c, f->face9e);
            RF4V(uint64_t, CMP_RVA_g_mmixRandomState) = f->rng;
            ((EffectFn)RF4(CMP_RVA_Effect_ApplyByKindAndSpawn))(task, f->kind, f->level);
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        RF4V(uint64_t, CMP_RVA_g_mmixRandomState) = rng;
        /* a contact-damage kind (EffectTask_BindDescriptorAndApply +0xED450, effect +568 bit 0x20) takes its cost
         * or heal from the caster with Actor_DecrementHP at the spawn: the puppet's HP stays what it was */
        if (stats) AT(int32_t, stats, 0) = hp;
        AT(uint16_t, a, A_FACING) = f9c;     /* the stream's again (the spawn read the cast's) */
        AT(uint16_t, a, A_FACING2) = f9e;
    }
}

/* ---------------------------------------------------------------- stream sampling */

static const CompState *snap_slot(const Snap *n, int slot)
{
    int i;
    for (i = 0; i < n->count && i < COMP_MAX; i++) if (n->e[i].slot == slot) return &n->e[i];
    return NULL;
}

static int32_t lerp_i(int32_t a, int32_t b, float t) { return a + (int32_t)((float)(b - a) * t); }

/* Sample slot `slot` at p->play: a = newest message at or before play holding the slot, b = the next
 * one with the same generation. Position/facing/clip time interpolated, the rest from the nearer. */
static int sample(const Peer *p, int slot, uint16_t room, CompState *out, float *animTime, uint32_t *srcU)
{
    const Snap *an = NULL;
    const CompState *a = NULL, *b = NULL;
    uint32_t aU = 0, bU = 0;
    int i;
    float t;
    for (i = 0; i < RING; i++) {   /* the newest message at or before play (whatever it holds) */
        const Snap *n = &p->ring[i];
        if (n->have && (double)n->su <= p->play && (!an || n->su > an->su)) an = n;
    }
    if (!an || an->map != room || !(a = snap_slot(an, slot))) return 0;   /* not (yet / any more) in that slot */
    aU = an->su;
    for (i = 0; i < RING; i++) {
        const Snap *n = &p->ring[i];
        const CompState *s;
        if (!n->have || n->su <= aU || n->map != room || !(s = snap_slot(n, slot))) continue;
        if (s->gen == a->gen && (!b || n->su < bU)) { b = s; bU = n->su; }
    }
    *out = *a;
    *animTime = a->anim_time;
    *srcU = aU;
    if (!b || bU - aU > 12) return 1;
    t = (float)((p->play - (double)aU) / (double)(bU - aU));
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    if (abs(b->x - a->x) > TELEPORT_Q12 || abs(b->y - a->y) > TELEPORT_Q12) {
        if (t >= 0.5f) { *out = *b; *animTime = b->anim_time; *srcU = bU; }
        return 1;
    }
    if (t >= 0.5f) { *out = *b; *srcU = bU; }
    out->x = lerp_i(a->x, b->x, t);
    out->y = lerp_i(a->y, b->y, t);
    out->z = lerp_i(a->z, b->z, t);
    out->depth = lerp_i(a->depth, b->depth, t);
    out->facing = (uint16_t)(a->facing + (int16_t)((float)(int16_t)(b->facing - a->facing) * t));
    if (a->anim == b->anim && b->anim_time >= a->anim_time) *animTime = a->anim_time + (b->anim_time - a->anim_time) * t;
    else *animTime = (t >= 0.5f) ? b->anim_time : a->anim_time;
    return 1;
}

static void advance_clock(Peer *p)
{
    double target = (double)p->newestU - INTERP_DELAY, err;
    if (!p->playValid) { p->play = target; p->playValid = 1; return; }
    p->play += 1.0;
    err = target - p->play;
    if (err > 30.0 || err < -30.0) p->play = target;
    else p->play += err * 0.05;
    if (p->play > (double)p->newestU) p->play = (double)p->newestU;
}

static void peer_drop_all(Peer *p, int peer, const char *why)
{
    int k;
    for (k = 0; k < COMP_MAX; k++) despawn(p, k, why);
    if (p->mountSet) { p->mountSet = NULL; puppet_set_mount(peer, NULL); }
    p->playValid = 0;
}

/* ---------------------------------------------------------------- barn monsters out with another player */

static uint8_t *mfr(int slot) { return (uint8_t *)RF4(CMP_RVA_g_MonsterFarmTable) + MFR_SIZE * slot; }

/* The farm records other (fresh) players have out, as a 200-entry map: owner puppet slot, 0 = none. */
static void remote_held(uint8_t out[FARM_RECORDS])
{
    int i, k;
    memset(out, 0, FARM_RECORDS);
    for (i = 1; i <= PUPPET_MAX_PEERS; i++) {
        Peer *p = &s_peer[i];
        if (!p->any || s_tick - p->heldTick >= HELD_STALE) continue;
        for (k = 0; k < COMP_MAX; k++) if (p->held[k] && p->held[k] <= FARM_RECORDS) out[p->held[k] - 1] = (uint8_t)i;
    }
}

/* This player's own party / mount actor of farm record `slot`, or NULL. */
static uint8_t *own_monster(int slot)
{
    uint8_t **pa = party(), *me = pa[0];
    int k;
    for (k = 1; k <= 2; k++)
        if (pa[k] && !task_killed(pa[k]) && AT(uint32_t, pa[k], A_CHAR) >= 48 && AT(int16_t, pa[k], A_FARM_SLOT) == slot) return pa[k];
    if (me && (AT(uint32_t, me, A_STATUS) & SF_RIDING) && AT(uint8_t *, me, A_HELD)) {
        uint8_t *m = AT(uint8_t *, me, A_HELD);
        if (!task_killed(m) && AT(int16_t, m, A_FARM_SLOT) == slot) return m;
    }
    return NULL;
}

static Susp *susp_of(const void *actor)
{
    int i;
    for (i = 0; i < MAX_SUSP; i++) if (actor && s_susp[i].actor == actor) return &s_susp[i];
    return NULL;
}

static void __fastcall susp_posttick(void *actor)
{
    uint8_t *a = (uint8_t *)actor, *node = AT(uint8_t *, a, A_NODE);
    memset(a + A_VEL, 0, 12);
    if (node) AT(uint32_t, node, N_FLAGS) |= 1;     /* hidden; the original post-tick (node sync, hit volumes) is not run */
}

static void __fastcall susp_destroy(void *actor, void *arg)
{
    Susp *e = susp_of(actor);
    DestroyFn orig = (e && e->destroy) ? e->destroy : (DestroyFn)RF4(CMP_RVA_Actor_DestroyAndFreeResources);
    if (e) {
        uint8_t *t = e->task;
        if (t && !e->orphan) {   /* put the hooks back before the original tears the task down */
            AT(void *, t, T_TICK) = e->tick;
            AT(void *, t, T_POST_TICK) = e->post;
            AT(void *, t, T_DESTROY) = (void *)e->destroy;
        }
        memset(e, 0, sizeof *e);
    }
    orig(actor, arg);
}

static void suspend(uint8_t *a, int slot)
{
    uint8_t *t = AT(uint8_t *, a, A_TASK);
    Susp *e = susp_of(a);
    int i;
    if (!t || task_killed(a) || AT(void *, t, T_DESTROY) == (void *)susp_destroy) return;
    if (e) memset(e, 0, sizeof *e);   /* a stale orphan with the same address */
    for (i = 0; i < MAX_SUSP && !e; i++) if (!s_susp[i].actor) e = &s_susp[i];
    for (i = 0; i < MAX_SUSP && !e; i++) if (s_susp[i].orphan) { e = &s_susp[i]; memset(e, 0, sizeof *e); }
    if (!e) return;
    e->actor = a; e->task = t; e->slot = (int16_t)slot;
    e->tick = AT(void *, t, T_TICK);
    e->post = AT(void *, t, T_POST_TICK);
    e->destroy = AT(DestroyFn, t, T_DESTROY);
    AT(void *, t, T_TICK) = (void *)comp_noop;
    AT(void *, t, T_POST_TICK) = (void *)susp_posttick;
    AT(void *, t, T_DESTROY) = (void *)susp_destroy;
    memset(a + A_VEL, 0, 12);
    mp_log("companions: barn monster %d (char %u) is out with another player; local copy suspended", slot, AT(uint32_t, a, A_CHAR));
}

static void resume(Susp *e, const char *why)
{
    uint8_t *t = e->task;
    if (!e->orphan && t && AT(void *, t, T_DESTROY) == (void *)susp_destroy) {
        AT(void *, t, T_TICK) = e->tick;
        AT(void *, t, T_POST_TICK) = e->post;
        AT(void *, t, T_DESTROY) = (void *)e->destroy;
        mp_log("companions: barn monster %d back (%s)", e->slot, why);
    }
    memset(e, 0, sizeof *e);
}

/* Every frame: suspend each barn actor here whose record another player has out; resume the rest. */
static void barn_tick(void)
{
    uint8_t held[FARM_RECORDS], *mng, *live[MNG_SLOTS];
    int j, i, nlive = 0;
    if (!world_ok()) return;   /* during an arrival the actors are being rebuilt; keep the state as it is */
    remote_held(held);
    if (s_echo) memset(held, 0, sizeof held);   /* mode=local: the echo's monsters are this player's own */
    mng = RF4V(uint8_t *, CMP_RVA_g_farmMonsterMng);
    if (mng)
        for (j = 0; j < MNG_SLOTS; j++) {
            uint8_t *sw = AT(uint8_t *, mng, 256 + 8 * j), *a;
            int16_t fs;
            if (!sw || !(a = AT(uint8_t *, sw, 0)) || task_killed(a)) continue;
            fs = AT(int16_t, a, A_FARM_SLOT);
            if (fs < 0 || fs >= FARM_RECORDS || own_monster(fs) == a) continue;   /* this player's own companion */
            live[nlive++] = a;
            if (held[fs] && !susp_of(a)) suspend(a, fs);
        }
    for (i = 0; i < MAX_SUSP; i++) {
        Susp *e = &s_susp[i];
        int inMng = 0;
        if (!e->actor || e->orphan) continue;
        for (j = 0; j < nlive; j++) if (live[j] == e->actor) inMng = 1;
        /* No longer in the barn list but not destroyed (susp_destroy would have dropped the entry), so
         * the task is still there: give its hooks back. */
        if (!inMng) { resume(e, "left the barn list"); continue; }
        if (!held[e->slot]) resume(e, "put away by the other player");
    }
}

void companions_return_monsters(int peer)
{
    uint8_t held[FARM_RECORDS], *mng;
    Peer *p;
    int k, j;
    if (!s_ok || peer < 1 || peer > PUPPET_MAX_PEERS) return;
    p = &s_peer[peer];
    remote_held(held);
    mng = RF4V(uint8_t *, CMP_RVA_g_farmMonsterMng);
    for (k = 0; k < COMP_MAX; k++) {
        int slot = p->held[k] - 1, here = 0;
        uint8_t *r;
        uint32_t f;
        if (!p->held[k] || slot >= FARM_RECORDS) continue;
        if ((held[slot] && held[slot] != peer) || own_monster(slot)) continue;   /* someone else has it out */
        r = mfr(slot);
        f = AT(uint32_t, r, MFR_FLAGS);
        if (!(f & 0x1000) || !(f & MFF_IN_PARTY)) continue;
        if (mng)
            for (j = 0; j < MNG_SLOTS; j++) {
                uint8_t *sw = AT(uint8_t *, mng, 256 + 8 * j), *a = sw ? AT(uint8_t *, sw, 0) : NULL;
                if (a && !task_killed(a) && AT(int16_t, a, A_FARM_SLOT) == slot) here = 1;
            }
        f &= ~0x970u;                                     /* MonsterFarm_RecallCompanionAndRehome: ~0x900, ~0x70 */
        if (!here) f &= ~MFF_SPAWNED;                     /* no actor of it on this PC: the barn may spawn it */
        AT(uint32_t, r, MFR_FLAGS) = f;
        if (AT(uint16_t, r, MFR_ROOM) != AT(uint8_t, r, MFR_HOME)) {
            AT(uint16_t, r, MFR_ROOM) = AT(uint8_t, r, MFR_HOME);
            AT(uint16_t, r, MFR_X) = 106 + 64;            /* the recall picks a random spot in 106..233 x 170..232 */
            AT(uint16_t, r, MFR_Y) = 170 + 31;
        }
        mp_log("companions: barn monster %d of player %d returned home (flags %08X)", slot, peer + 1, f);
    }
    memset(p->held, 0, sizeof p->held);
}

/* ---------------------------------------------------------------- API */

int companions_install(void)
{
    int i;
    s_ok = 0;
    for (i = 0; i < (int)(sizeof s_sig / sizeof s_sig[0]); i++) {
        if (memcmp(RF4(s_sig[i].rva), s_sig[i].b, s_sig[i].n)) {
            mp_log("companions: %s at +%X has unexpected bytes; companion puppets disabled", s_sig[i].name, s_sig[i].rva);
            return 0;
        }
    }
    memset(s_peer, 0, sizeof s_peer);
    for (i = 0; i <= PUPPET_MAX_PEERS; i++) { int k; for (k = 0; k < COMP_MAX; k++) s_peer[i].act[k] = -1; }
    memset(s_act, 0, sizeof s_act);
    s_okEmote = !memcmp(RF4(CMP_RVA_Actor_ShowEmote), s_sigEmote, sizeof s_sigEmote);
    if (!s_okEmote) mp_log("companions: Actor_ShowEmote at +%X has unexpected bytes; companion emotes off", CMP_RVA_Actor_ShowEmote);
    s_okIcon = 1;
    for (i = 0; i < (int)(sizeof s_sigIcon / sizeof s_sigIcon[0]); i++)
        if (memcmp(RF4(s_sigIcon[i].rva), s_sigIcon[i].b, sizeof s_sigIcon[i].b)) {
            mp_log("companions: %s at +%X has unexpected bytes; companion status icons off", s_sigIcon[i].name, s_sigIcon[i].rva);
            s_okIcon = 0;
            break;
        }
    s_okSfx = !memcmp(RF4(CMP_RVA_Sfx_PlayAtWorldPos), s_sigSfx, sizeof s_sigSfx);
    s_capSfx = 0;
    if (!s_okSfx) mp_log("companions: Sfx_PlayAtWorldPos at +%X has unexpected bytes; companion sounds off", CMP_RVA_Sfx_PlayAtWorldPos);
    else {
        /* the op 45 entry of g_animEventOpHandlerTable: an absolute pointer to AnimEvent_Op45_PlaySfxAtActor */
        uint64_t was = (uint64_t)(uintptr_t)RF4(CMP_RVA_AnimEvent_Op45), now = (uint64_t)(uintptr_t)op45_hook;
        int n = 0;
        if (!memcmp(RF4(CMP_RVA_AnimEvent_Op45), s_sigOp45, sizeof s_sigOp45)
            && patch_bytes(CMP_RVA_AnimEventOp45Entry, (const uint8_t *)&was, (const uint8_t *)&now, 8, "anim-event op 45 entry (companion sounds)"))
            s_capSfx = 1;
        else mp_log("companions: anim-event op 45 not hooked; companion attack sounds are not sent");
        for (i = 0; i < (int)(sizeof k_voiceSites / sizeof k_voiceSites[0]); i++)
            n += hook_call(k_voiceSites[i], CMP_RVA_Sfx_PlayAtWorldPos, (void *)voice_sfx_hook);
        if (n) s_capSfx = 1;
        if (n < (int)(sizeof k_voiceSites / sizeof k_voiceSites[0]))
            mp_log("companions: %d of %d villager voice calls hooked", n, (int)(sizeof k_voiceSites / sizeof k_voiceSites[0]));
    }
    /* v4: effects. Replayed only when pvp.c's pair patch (which calls companions_pair_filter first) is in: without
     * it a replayed effect would hit and heal for real here. */
    s_okFx = s_capFx = 0;
    s_pairOk = !memcmp(RF4(CMP_RVA_PairCallSite), s_pvpPairPatch, sizeof s_pvpPairPatch);
    s_okBoss = s_pairOk && !memcmp(RF4(CMP_RVA_BossBgmTest), s_sigBossBgm, sizeof s_sigBossBgm)
               && !memcmp(RF4(CMP_RVA_BossKillAggregateCall), s_sigBossAggr, sizeof s_sigBossAggr);
    if (!s_okBoss) mp_log("companions: %s; boss companions are not shown", s_pairOk ? "boss spawn branch has unexpected bytes" : "pvp pair handler not in");
    memset(s_fxRec, 0xFF, sizeof s_fxRec);   /* kind COMP_FX_NONE: no casts yet */
    if (memcmp(RF4(CMP_RVA_Effect_ApplyByKindAndSpawn), s_sigEffect, sizeof s_sigEffect))
        mp_log("companions: Effect_ApplyByKindAndSpawn at +%X has unexpected bytes; companion effects off", CMP_RVA_Effect_ApplyByKindAndSpawn);
    else {
        uint64_t was = (uint64_t)(uintptr_t)RF4(CMP_RVA_AnimEvent_Op43), now = (uint64_t)(uintptr_t)op43_hook;
        s_okFx = s_pairOk;
        if (!s_okFx) mp_log("companions: pvp pair handler not in; companion effects are not replayed (they would hit here)");
        if (!memcmp(RF4(CMP_RVA_AnimEvent_Op43), s_sigOp43, sizeof s_sigOp43)
            && patch_bytes(CMP_RVA_AnimEventOp43Entry, (const uint8_t *)&was, (const uint8_t *)&now, 8, "anim-event op 43 entry (companion effects)"))
            s_capFx = 1;
        else mp_log("companions: anim-event op 43 not hooked; companion effects are not sent");
    }
    /* v5: the player's own effects. Recorded through the op 43 entry (above) and the op 42 entry; cast on puppets
     * only when the pair filter is in (pvp.c), the dispatchers' bytes are as expected and g_effectKindSpawnTable
     * still holds the handlers this code was checked against (kinds 0, 46, 50) */
    memset(s_pfxRec, 0, sizeof s_pfxRec);
    s_capPfx43 = s_capFx;
    s_capPfx42 = 0;
    if (!memcmp(RF4(CMP_RVA_AnimEvent_Op42), s_sigOp42, sizeof s_sigOp42)) {
        uint64_t was = (uint64_t)(uintptr_t)RF4(CMP_RVA_AnimEvent_Op42), now = (uint64_t)(uintptr_t)op42_hook;
        if (patch_bytes(CMP_RVA_AnimEventOp42Entry, (const uint8_t *)&was, (const uint8_t *)&now, 8, "anim-event op 42 entry (player effects)"))
            s_capPfx42 = 1;
    }
    if (!s_capPfx42) mp_log("companions: anim-event op 42 not hooked; the player's weapon-skill visuals are not sent");
    if (s_capPfx43)   /* bodysfx (2026-11-29): the player's casts made without op 43 (the fishing splash) */
        for (i = 0; i < (int)(sizeof k_directCastSites / sizeof k_directCastSites[0]); i++)
            if (!hook_call(k_directCastSites[i], CMP_RVA_Effect_ApplyByKindAndSpawn, (void *)direct_cast_hook))
                mp_log("companions: the player's cast at +%X is not sent", k_directCastSites[i]);
    s_okPfx = s_pairOk && !memcmp(RF4(CMP_RVA_MagicEffect_TriggerByDispatchIndex), s_sigDispatch, sizeof s_sigDispatch)
              && !memcmp(RF4(CMP_RVA_Action_TriggerAttacker), s_sigTrigger, sizeof s_sigTrigger)
              && RF4V(void *, CMP_RVA_g_effectKindSpawnTable) == RF4(CMP_RVA_Kind0Handler)
              && RF4V(void *, CMP_RVA_g_effectKindSpawnTable + 8u * 46) == RF4(CMP_RVA_Kind46Handler)
              && RF4V(void *, CMP_RVA_g_effectKindSpawnTable + 8u * 50) == RF4(CMP_RVA_Kind50Handler);
    if (!s_okPfx) mp_log("companions: %s; other players' spells are not shown here", s_pairOk ? "effect dispatch has unexpected bytes" : "pvp pair handler not in");
    /* partyheal: needs the dispatch (s_okPfx), the op 43 entry (to see the casts), Cure All's handler still in
     * kind 47 and the functions the heal itself calls */
    s_healOutN = s_healInN = 0;
    s_okHeal = s_okPfx && s_capFx && !memcmp(RF4(CMP_RVA_nsFileArchive_GetData), s_sigGetData, sizeof s_sigGetData)
               && !memcmp(RF4(CMP_RVA_Actor_DecrementHP), s_sigDecHp, sizeof s_sigDecHp)
               && !memcmp(RF4(CMP_RVA_DamageNumber_SpawnWithStyle), s_sigNumStyle, sizeof s_sigNumStyle)
               && RF4V(void *, CMP_RVA_g_effectKindSpawnTable + 8u * 47) == RF4(CMP_RVA_Kind47Handler);
    if (!s_okHeal) mp_log("companions: healing other players is off (functions not as expected)");
    s_ok = 1;
    mp_log("companions: installed (state %u bytes, message up to %u; status icons %s, sounds %s, effects %s, bosses %s, player effects %s/%s)", (unsigned)sizeof(CompState),
           (unsigned)sizeof(MsgCompanions), s_okIcon ? "on" : "off", !s_okSfx ? "off" : s_capSfx ? "on" : "played, not sent",
           s_okFx && s_capFx ? "on" : s_okFx ? "replayed, not sent" : s_capFx ? "sent, not replayed" : "off", s_okBoss ? "on" : "off",
           s_capPfx43 ? (s_capPfx42 ? "sent" : "spells sent") : (s_capPfx42 ? "skills sent" : "not sent"), s_okPfx ? "shown" : "not shown");
    return 1;
}

/* This PC's streamed actors per CSLOT_* (NULL = none); *mountOut = the ridden monster. */
static void own_actors(uint8_t *out[COMP_MAX], uint8_t **mountOut)
{
    uint8_t **pa = party(), *me = pa[0], *mount = NULL;
    int k;
    memset(out, 0, sizeof(uint8_t *) * COMP_MAX);
    *mountOut = NULL;
    if (!me) return;
    if ((AT(uint32_t, me, A_STATUS) & SF_RIDING) && AT(uint8_t *, me, A_HELD)) mount = AT(uint8_t *, me, A_HELD);
    for (k = 1; k <= 2; k++)
        if (pa[k] && pa[k] != me && !task_killed(pa[k])) out[k - 1] = pa[k];
    if (mount && mount != pa[1] && mount != pa[2] && !task_killed(mount)) out[CSLOT_MOUNT] = mount;
    *mountOut = mount;
}

static void capture_one(CompState *o, uint8_t *a, int slot, int isMount)
{
    uint8_t *model = AT(uint8_t *, a, A_MODEL), *node = AT(uint8_t *, a, A_NODE), *stats = AT(uint8_t *, a, A_STATS);
    int32_t tx = AT(int32_t, a, A_TILE_X), ty = AT(int32_t, a, A_TILE_Y);
    memset(o, 0, sizeof *o);
    if (s_capActor[slot] != a) { s_capActor[slot] = a; s_capGen[slot]++; }
    o->slot = (uint8_t)slot;
    o->gen = s_capGen[slot];
    o->char_id = (uint16_t)AT(uint32_t, a, A_CHAR);
    o->x = AT(int32_t, a, A_X);
    o->y = AT(int32_t, a, A_Y);
    o->z = AT(int32_t, a, A_Z);
    o->depth = AT(int32_t, a, A_DEPTH);
    o->facing = AT(uint16_t, a, A_FACING);
    o->model_yaw = AT(uint16_t, a, A_MODEL_YAW);
    o->anim = (uint16_t)AT(uint32_t, a, A_ANIM_ID);
    o->action_state = (uint16_t)AT(int32_t, a, A_ACTION_STATE);
    if (model) {
        float r = AT(float, model, M_RATE) * 256.0f;
        if (AT(uint32_t, model, N_FLAGS) & M_FLAG_LOOP) o->flags |= CSF_LOOP;
        o->anim_time = AT(float, model, M_TIME);
        o->rate_q8 = (int16_t)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
    }
    if (node && (AT(uint32_t, node, N_FLAGS) & 1)) o->flags |= CSF_HIDDEN;
    if (isMount) o->flags |= CSF_MOUNT;
    if (o->char_id < 48) o->flags |= CSF_VILLAGER;
    if (stats && AT(int32_t, stats, 0) <= 0) o->flags |= CSF_KO;
    if (puppet_actor_dizzy(a)) o->flags |= CSF_DIZZY;   /* stunfx: dizzy (puppet.c, DESIGN.md section 7 "Dizzy") */
    if (stats && AT(int32_t, stats, 0) > 0) {   /* v3: HP for the HUD bar, 1..255 while alive */
        int32_t hp = AT(int32_t, stats, 0), mx = AT(int32_t, stats, 8);
        int64_t q = mx > 0 ? (int64_t)hp * 255 / mx : 255;
        o->hp_q8 = (uint8_t)(q < 1 ? 1 : q > 255 ? 255 : q);
    }
    o->ailments = (uint8_t)(AT(uint32_t, a, A_AILMENTS) & 0x7F);
    o->sfx_seq = s_sfxSeq[slot];
    memcpy(o->sfx, s_sfxId[slot], sizeof o->sfx);
    o->fx_seq = s_fxSeq[slot];
    memcpy(o->fx, s_fxRec[slot], sizeof o->fx);
    emote_watch(slot, a);
    {
        uint32_t ic = s_emoLast[slot];
        o->emote = (uint8_t)((ic <= EMOTE_MAX ? ic : 0) | ((s_emoSeq[slot] & 7u) << 5));
    }
    o->scale = (uint16_t)AT(int32_t, a, A_SCALE);
    o->model_res = (uint16_t)AT(uint32_t, a, A_MODEL_RES);
    o->model_base = AT(uint16_t, a, A_MODEL_BASE);
    o->anim_base = AT(uint16_t, a, A_ANIM_BASE);
    o->outfit = AT(uint16_t, a, A_OUTFIT);
    o->tile_x = (int8_t)(tx > 127 ? 127 : tx < -128 ? -128 : tx);
    o->tile_y = (int8_t)(ty > 127 ? 127 : ty < -128 ? -128 : ty);
    if (o->char_id >= 48) {
        int16_t fs = AT(int16_t, a, A_FARM_SLOT);
        if (fs >= 0 && fs < FARM_RECORDS) o->farm_slot_p1 = (uint8_t)(fs + 1);
    }
    if (stats && o->char_id < 48) {
        uint8_t *ss = AT(uint8_t *, a, A_SIGNAL_SLOT);
        int k;
        o->weapon = AT(uint16_t, stats, STATS_WEAPON);
        o->shield = AT(uint16_t, stats, STATS_SHIELD);
        o->accessory = AT(uint16_t, stats, STATS_ACCESSORY);
        if (ss)
            for (k = 0; k < 3; k++) {
                uint8_t *m = AT(uint8_t *, ss, s_slotOff[k]);
                if (m && (AT(uint32_t, m, N_FLAGS) & 1)) o->equip_hide |= s_hideBit[k];
            }
    }
}

int companions_capture(MsgCompanions *m)
{
    uint8_t *own[COMP_MAX], *mount;
    int k, n = 0;
    memset(m, 0, sizeof *m);
    m->version = COMP_VER;
    m->seq = (uint16_t)mp_tick();
    if (!s_ok || !world_ok() || !party()[0]) return 0;
    m->map = room_id();
    own_actors(own, &mount);
    for (k = 0; k < COMP_MAX; k++) {
        if (!own[k]) { s_capActor[k] = NULL; continue; }
        capture_one(&m->e[n++], own[k], k, own[k] == mount);
    }
    m->count = (uint8_t)n;
    {   /* v5: the player's own effects follow the entries */
        PlayerFxBlock *b = (PlayerFxBlock *)((uint8_t *)m + COMP_MSG_HDR + n * (int)sizeof(CompState));
        memset(b, 0, sizeof *b);
        b->seq = s_pfxSeq;
        memcpy(b->fx, s_pfxRec, sizeof b->fx);
    }
    pfx_visual_capture((PlayerFxVisualBlock *)((uint8_t *)m + COMP_MSG_HDR + n * (int)sizeof(CompState) + sizeof(PlayerFxBlock)));
    return COMP_MSG_LEN(n);
}

void companions_on_message(int peer, const MsgCompanions *m, int len)
{
    Peer *p;
    Snap *n;
    uint32_t su;
    int16_t d = 0;
    int i;
    if (!s_ok || peer < 1 || peer > PUPPET_MAX_PEERS || !m || len < COMP_MSG_HDR) return;
    if (m->version != COMP_VER || m->count > COMP_MAX || len < COMP_MSG_HDR + m->count * (int)sizeof(CompState)) return;
    p = &s_peer[peer];
    if (p->any) {
        d = (int16_t)(m->seq - p->newest);
        if (d < -600) { for (i = 0; i < RING; i++) p->ring[i].have = 0; p->any = 0; p->playValid = 0; p->pfxInit = 0; }   /* sender restarted */
        else if (d <= -(RING * COMP_SEND_EVERY)) return;                                               /* too old */
        else if (d == 0) return;                                                                       /* duplicate */
    }
    su = p->any ? p->newestU + (uint32_t)(int32_t)d : SEQ_BASE + m->seq;
    n = &p->ring[0];
    for (i = 0; i < RING; i++) {   /* overwrite a free or the oldest entry */
        if (!p->ring[i].have) { n = &p->ring[i]; break; }
        if (p->ring[i].su < n->su) n = &p->ring[i];
    }
    n->su = su;
    n->have = 1;
    n->count = m->count;
    n->map = m->map;
    memcpy(n->e, m->e, m->count * sizeof(CompState));
    if (!p->any || d > 0) {
        p->newest = m->seq; p->newestU = su; p->rxTick = s_tick; p->map = m->map;
        memset(p->held, 0, sizeof p->held);
        for (i = 0; i < m->count && i < COMP_MAX; i++) p->held[i] = m->e[i].farm_slot_p1;
        p->heldTick = s_tick;
        /* v5/v6: the player's effects and caster-side visual state. */
        if (len >= COMP_MSG_LEN(m->count)) {
            pfx_receive(p, (const PlayerFxBlock *)((const uint8_t *)m + COMP_MSG_HDR + m->count * (int)sizeof(CompState)), s_echoDx);
            pfx_visual_receive(p, (const PlayerFxVisualBlock *)((const uint8_t *)m + COMP_MSG_HDR + m->count * (int)sizeof(CompState)
                                + sizeof(PlayerFxBlock)), su, s_echoDx);
        }
    }
    p->any = 1;
}

void companions_tick(void)
{
    int i, k, fieldNow, scene;
    uint16_t room;
    if (!s_ok) return;
    s_tick++;
    fieldNow = field_ok();
    room = room_id();
    scene = scene_on();
    memset(s_fxPending, 0, sizeof s_fxPending);
    if (world_ok()) {   /* sender: see every +320 change, not only those at the 30 Hz capture */
        uint8_t *own[COMP_MAX], *mount;
        own_actors(own, &mount);
        for (k = 0; k < COMP_MAX; k++) emote_watch(k, own[k]);
    }
    if (s_healInN) heal_run();   /* partyheal: heals other players' spells gave this PC's party */
    for (i = 1; i <= PUPPET_MAX_PEERS; i++) {
        Peer *p = &s_peer[i];
        uint8_t *mountNow = NULL;
        /* companions live with the player puppet: same map, in the field, not stale */
        int want = fieldNow && p->any && (s_tick - p->rxTick) < STALE_TICKS && p->map == room && puppet_actor(i) != NULL;
        if (!want) {
            for (k = 0; k < COMP_MAX; k++) if (p->act[k] >= 0) { peer_drop_all(p, i, !fieldNow ? "field not ready" : "player gone / elsewhere / stale"); break; }
            p->playValid = 0;
            if (p->mountSet) { p->mountSet = NULL; puppet_set_mount(i, NULL); }
            continue;
        }
        advance_clock(p);
        for (k = 0; k < COMP_MAX; k++) {
            CompState c;
            float animTime;
            uint32_t srcU = 0;
            Act *e = p->act[k] >= 0 ? &s_act[p->act[k]] : NULL;
            uint8_t *a;
            int have = sample(p, k, room, &c, &animTime, &srcU);
            const char *skip = NULL;
            if (!have) { if (e) despawn(p, k, "left the party"); continue; }
            if (!char_supported(c.char_id)) skip = "unsupported char";
            else if (c.char_id < 48 && scene) skip = "scene";
            else if (c.char_id < 48 && !s_echo && villager_here(c.char_id)) skip = "villager present here";
            else if (c.farm_slot_p1 && c.farm_slot_p1 <= FARM_RECORDS && !s_echo && own_monster(c.farm_slot_p1 - 1))
                skip = "barn monster in this player's own party";
            if (e && (e->gen != c.gen || e->chr != c.char_id || e->dying || !e->actor)) { despawn(p, k, "slot changed"); e = NULL; }
            if (skip) {
                if (e) despawn(p, k, skip);
                continue;
            }
            if (!e) {
                if (p->failChar[k] == c.char_id && p->spawnFails[k] > 3) continue;
                e = spawn(i, &c);
                if (!e) { if (p->failChar[k] != c.char_id) { p->failChar[k] = c.char_id; p->spawnFails[k] = 0; } p->spawnFails[k]++; continue; }
                p->act[k] = (int)(e - s_act);
            }
            a = e->actor;
            apply_appearance(e, a, &c);
            memcpy(a + A_PREV, a + A_X, 12);
            AT(int32_t, a, A_X) = c.x;
            AT(int32_t, a, A_Y) = c.y;
            AT(int32_t, a, A_Z) = c.z;
            AT(int32_t, a, A_DEPTH) = c.depth;
            AT(int32_t, a, A_TILE_X) = c.tile_x;
            AT(int32_t, a, A_TILE_Y) = c.tile_y;
            AT(uint16_t, a, A_FACING) = AT(uint16_t, a, A_FACING2) = c.facing;
            AT(uint16_t, a, A_MODEL_YAW) = c.model_yaw;
            memset(a + A_VEL, 0, 12);
            apply_anim(e, a, &c, animTime);
            apply_equipment(e, a, &c);
            e->hide = (c.flags & CSF_HIDDEN) || scene;
            puppet_dizzy_show(a, (c.flags & CSF_DIZZY) != 0, !e->hide);   /* stunfx: the dizzy chicks */
            apply_emote(e, a, &c, srcU);
            apply_sfx(e, a, &c, srcU);
            s_fxPending[i][k].entry = e;
            s_fxPending[i][k].actor = a;
            s_fxPending[i][k].state = c;
            s_fxPending[i][k].srcU = srcU;
            e->ail = c.ailments;
            e->hpq = c.hp_q8;
            e->hpOk = (c.hp_q8 || (c.flags & CSF_KO)) && !(c.flags & CSF_MOUNT);
            if (!(c.flags & CSF_KO) != !e->ko) {
                e->ko = (c.flags & CSF_KO) != 0;
                mp_log("companions: peer %d slot %d char %u %s (state %u, clip %u)", i, k, c.char_id,
                       e->ko ? "knocked out" : "back up", c.action_state, c.anim);
            }
            if (c.flags & CSF_MOUNT) mountNow = a;
        }
        if (mountNow != p->mountSet) { p->mountSet = mountNow; puppet_set_mount(i, mountNow); }
    }
    barn_tick();
}

/* Homing and hit effects need the mirrored monsters' body volumes in the hit pool. monsters_tick()
 * registers those after companions_tick(), so replay all queued effects here before the game runs tasks. */
void companions_effects_tick(void)
{
    int i, k;
    if (!s_ok) return;
    pfx_hooks_prune();
    for (i = 1; i <= PUPPET_MAX_PEERS; i++) {
        Peer *p = &s_peer[i];
        if (p->pfxN) pfx_run(i, p);
        pfx_visual_apply(p);
        for (k = 0; k < COMP_MAX; k++) {
            if (s_fxPending[i][k].entry && s_fxPending[i][k].actor)
                apply_fx(s_fxPending[i][k].entry, s_fxPending[i][k].actor,
                         &s_fxPending[i][k].state, s_fxPending[i][k].srcU);
        }
    }
}

void *companions_actor(int peer, int slot)
{
    int idx;
    const Act *e;
    if (!s_ok || peer < 1 || peer > PUPPET_MAX_PEERS || slot < 0 || slot >= COMP_MAX) return NULL;
    idx = s_peer[peer].act[slot];
    if (idx < 0 || idx >= MAX_ACT) return NULL;
    e = &s_act[idx];
    if (!e->actor || e->dying || task_killed(e->actor)) return NULL;
    return e->actor;
}

void *companions_hp(int peer, int slot, float *frac)
{
    const Act *e;
    void *a = companions_actor(peer, slot);
    if (!a || !(e = act_of(a)) || e->hide || !e->hpOk) return NULL;
    if (frac) *frac = e->hpq / 255.0f;
    return a;
}

void companions_world_unloading(void)
{
    int i, k;
    pfx_hooks_clear(0);
    memset(s_pfxRoots, 0, sizeof s_pfxRoots);
    /* the game tears the task tree down; comp_destroy still runs per actor and frees its entry */
    for (i = 0; i <= PUPPET_MAX_PEERS; i++) {
        for (k = 0; k < COMP_MAX; k++) s_peer[i].act[k] = -1;
        s_peer[i].playValid = 0;
        s_peer[i].mountSet = NULL;
        s_peer[i].pfxN = 0;   /* v5: nothing in flight survives a teardown */
        memset(s_peer[i].pfxRoots, 0, sizeof s_peer[i].pfxRoots);
        s_peer[i].pfxVisualHave = 0;
    }
    s_healInN = s_healOutN = 0;   /* partyheal: a heal belongs to the place it was cast on */
    for (i = 0; i < MAX_ACT; i++) if (s_act[i].actor) s_act[i].dying = 1;
    for (i = 0; i < MAX_SUSP; i++) if (s_susp[i].actor) s_susp[i].orphan = 1;   /* susp_destroy still chains */
    memset(s_capActor, 0, sizeof s_capActor);
    memset(s_emoActor, 0, sizeof s_emoActor);
}

void companions_forget_peer(int peer)
{
    Peer *p;
    int i;
    if (!s_ok || peer < 1 || peer > PUPPET_MAX_PEERS) return;
    p = &s_peer[peer];
    pfx_hooks_clear(peer);
    peer_drop_all(p, peer, "peer left");
    for (i = 0; i < RING; i++) p->ring[i].have = 0;
    p->any = 0;
    p->pfxInit = 0;
    p->pfxN = 0;
    memset(p->pfxRoots, 0, sizeof p->pfxRoots);
    p->pfxVisualHave = 0;
    p->healInit = 0;   /* partyheal: a rejoined game numbers its heals from 1 again */
    memset(p->held, 0, sizeof p->held);   /* its monsters stop counting as out: barn_tick resumes them */
    /* now, not on the next tick: a session end (mp.c) may run companions_world_unloading right after this,
     * which would orphan the suspensions and leave those barn monsters hidden until the map unloads */
    if (world_ok()) __try { barn_tick(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

/* ---------------------------------------------------------------- mode=local echo */

void companions_local_echo(int on, int delay, int32_t dx_q12)
{
    static MsgCompanions hist[64];
    static int histLen[64];
    static uint32_t n;
    MsgCompanions s;
    int len, k;
    if (!on) {
        if (s_echo) { companions_forget_peer(1); s_echo = 0; n = 0; }
        return;
    }
    s_echo = 1;
    if (delay < 0) delay = 0;
    if (delay > 60) delay = 60;
    histLen[n % 64] = companions_capture(&hist[n % 64]);
    n++;
    if (n <= (uint32_t)delay || (n % COMP_SEND_EVERY)) return;
    s = hist[(n - 1 - delay) % 64];
    len = histLen[(n - 1 - delay) % 64];
    if (len <= 0) return;
    for (k = 0; k < s.count; k++) s.e[k].x += dx_q12;
    s_echoDx = dx_q12;   /* v5: the player's effects leave from the echo body */
    companions_on_message(1, &s, len);
    s_echoDx = 0;
}
