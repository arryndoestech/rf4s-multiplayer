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
 * companions_install() checks the first bytes of every function used. */
#include <windows.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>
#include "rf4s.h"
#include "patch.h"
#include "puppet.h"
#include "companions.h"
#include "charmodel.h"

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
#define CMP_EFFECT_KINDS                            452       /* g_effectKindSpawnTable entries (kind 452 is past its end) */
/* v4: boss companions (char 200..253): the two global side effects of Actor_SpawnByCharId's boss branch, undone */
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
    AT(float, model, M_TIME) = t - rate;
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
        if (a && op) sfx_note_actor(a, AT(uint32_t, op, 4));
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

/* not replayed (g_effectKindSpawnTable +0x4CE330 handler, or what it starts, acts outside hit volumes):
 *   46, 47, 49..52, 324, 325, 426..428: Combat_BroadcastAlert* / Combat_BroadcastMagicHit* / Combat_CastMagicOnLowestHpCompanion
 *        (+0xF0A40..+0xF1B00): walk g_playerActor and the hostiles and apply directly (heals, alerts, hits);
 *   246, 247, 319..323, 352: Monster_SpawnLeveledAndTrackInKillList (+0x138C80): real monsters here;
 *   348: Player_gainEXP and ItemDrop_SpawnInWorld;
 *   100, 116, 117, 211, 229, 230, 236, 239..245, 252, 253, 315, 326..332, 358, 359: dispatch slot 41's
 *        Effect_AttackActionTrigger_Tick (+0x10AD60) starts combat actions (grabs) on the caster;
 *   118, 129, 213..215, 225, 226, 263, 264: their ticks cast further kinds (Effect_ApplyByKindAndSpawn) later;
 *   164, 203, 309, 310: read g_playerActor (a random ally, homing to the player); 313: camera;
 *   380..383: read game flags (not in any shipped timeline). */
static int fx_replayable(uint16_t k)
{
    if (k >= CMP_EFFECT_KINDS) return 0;
    switch (k) {
    case 46: case 47: case 49: case 50: case 51: case 52: case 324: case 325: case 426: case 427: case 428:
    case 246: case 247: case 319: case 320: case 321: case 322: case 323: case 352:
    case 348:
    case 100: case 116: case 117: case 211: case 229: case 230: case 236: case 239: case 240: case 241: case 242:
    case 243: case 244: case 245: case 252: case 253: case 315: case 326: case 327: case 328: case 329: case 330:
    case 331: case 332: case 358: case 359:
    case 118: case 129: case 213: case 214: case 215: case 225: case 226: case 263: case 264:
    case 164: case 203: case 309: case 310: case 313:
    case 380: case 381: case 382: case 383:
        return 0;
    }
    return 1;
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

int companions_pair_filter(void *av, void *bv)
{
    int i, any = 0;
    if (!s_ok || !av || !bv) return 0;
    for (i = 0; i < MAX_ACT && !any; i++) if (s_act[i].actor) any = 1;   /* no companion puppet: nothing to do */
    if (!any) return 0;
    if (puppet_depth((const uint8_t *)av) >= 0) return 1;   /* the attacker is the puppet's or in its subtree */
    if (puppet_depth((const uint8_t *)bv) > 0) return 1;    /* the target is in its subtree (not monsters.c's hurt volume) */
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

static int64_t __fastcall op43_hook(void *animTask)
{
    uint8_t *t = (uint8_t *)animTask, *a = NULL, *op = NULL;
    uint16_t kind0 = 0;
    int slot = -1;
    int32_t arg = 0;
    CompFx f;
    int64_t r;
    memset(&f, 0, sizeof f);
    __try {
        a = t ? AT(uint8_t *, t, 0x20) : NULL;
        op = t ? AT(uint8_t *, t, 0x18) : NULL;
        if (a && op && (slot = fx_slot_of(a)) >= 0) {
            arg = AT(int32_t, op, 4);
            f.face9c = AT(uint16_t, a, A_FACING);
            f.face9e = AT(uint16_t, a, A_FACING2);
            f.rng = RF4V(uint64_t, CMP_RVA_g_mmixRandomState);
            kind0 = RF4V(uint16_t, CMP_RVA_g_currentEffectKind);
            RF4V(uint16_t, CMP_RVA_g_currentEffectKind) = COMP_FX_NONE;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { slot = -1; }
    r = ((AnimOpFn)RF4(CMP_RVA_AnimEvent_Op43))(animTask);
    if (slot >= 0) {
        uint16_t k = RF4V(uint16_t, CMP_RVA_g_currentEffectKind);
        if (k == COMP_FX_NONE) RF4V(uint16_t, CMP_RVA_g_currentEffectKind) = kind0;   /* refused by a gate: nothing cast */
        else if (arg == 0 || arg == -1 || (uint32_t)arg == k) {
            f.kind = k;
            f.level = RF4V(int16_t, CMP_RVA_g_currentEffectLevel);
            fx_push(slot, &f);
        }
    }
    return r;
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
            AT(uint16_t, a, A_FACING2) = f->face9e;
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
    s_ok = 1;
    mp_log("companions: installed (state %u bytes, message up to %u; status icons %s, sounds %s, effects %s, bosses %s)", (unsigned)sizeof(CompState),
           (unsigned)sizeof(MsgCompanions), s_okIcon ? "on" : "off", !s_okSfx ? "off" : s_capSfx ? "on" : "played, not sent",
           s_okFx && s_capFx ? "on" : s_okFx ? "replayed, not sent" : s_capFx ? "sent, not replayed" : "off", s_okBoss ? "on" : "off");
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
    return COMP_MSG_HDR + n * (int)sizeof(CompState);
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
        if (d < -600) { for (i = 0; i < RING; i++) p->ring[i].have = 0; p->any = 0; p->playValid = 0; }   /* sender restarted */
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
    if (world_ok()) {   /* sender: see every +320 change, not only those at the 30 Hz capture */
        uint8_t *own[COMP_MAX], *mount;
        own_actors(own, &mount);
        for (k = 0; k < COMP_MAX; k++) emote_watch(k, own[k]);
    }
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
            apply_emote(e, a, &c, srcU);
            apply_sfx(e, a, &c, srcU);
            apply_fx(e, a, &c, srcU);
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
    /* the game tears the task tree down; comp_destroy still runs per actor and frees its entry */
    for (i = 0; i <= PUPPET_MAX_PEERS; i++) {
        for (k = 0; k < COMP_MAX; k++) s_peer[i].act[k] = -1;
        s_peer[i].playValid = 0;
        s_peer[i].mountSet = NULL;
    }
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
    peer_drop_all(p, peer, "peer left");
    for (i = 0; i < RING; i++) p->ring[i].have = 0;
    p->any = 0;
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
    companions_on_message(1, &s, len);
}
