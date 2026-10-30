/* puppet.c: remote players shown as inert player actors ("puppets").
 *
 * A puppet is made by the game's own Player_CreatePlayerActorTask, then:
 *   - taken OUT of g_playerActor[] / the party ActorInner array right after creation, so party
 *     loops (monster targeting, camera, party HUD, save, sleep, companions) never see it and it
 *     never takes a companion's slot;
 *   - its task hooks are replaced: pre-tick = Actor_PreTickFrameCleanupAndDecay only (no input
 *     mirror, no Player_TickFacingTileActAndTriggers = no hit volumes, interact, doors, exits);
 *     state tick = nothing (no movement / state machine); post-tick = Actor_SyncSceneNodeTransformAndAnim
 *     only (no physics integration, no hazards, no HitTask registration = no push, no damage);
 *     destroy = a wrapper that keeps g_playerActor[], g_playerEquipmentBonus and the HUD intact;
 *   - its position, facing, model and animation are written from received PuppetState.
 * No exe code is patched. See DESIGN.md section 7 (and section 15 for every RVA). */
#include <windows.h>
#include <string.h>
#include <math.h>
#include <float.h>
#include <stdlib.h>
#include "rf4s.h"
#include "patch.h"
#include "puppet.h"
#include "monsters.h"
#include "adaptdelay.h"
#include "charmodel.h"
#include "pvp.h"
#include "fault.h"
#include "sleep.h"
#include "stunfx_logic.h"
#include "netguard.h"   /* secgame: checks on received values (DESIGN.md section 21.2) */

/* ---------------------------------------------------------------- RF4S.exe RVAs (move to rf4s.h) */
#define PUP_RVA_g_playerActor            0xE15078  /* Actor_t*[3] */
#define PUP_RVA_g_partyInner             0xE15090  /* ActorInner_t*[3] (creator writes it too) */
#define PUP_RVA_g_gameMainTask           0xE12878
#define PUP_RVA_g_currentMapTask         0xE15188
#define PUP_RVA_g_currentScene           0xE98FA8
#define PUP_RVA_g_globalGameStateFlags   0xE94F6C
#define PUP_RVA_g_currentRoomId          0x9EC578  /* u16 base room id (Game_BootMainWorld / Scene_FinalizeMajorTransition) */
#define PUP_RVA_g_playerEquipmentBonus   0xE7294C  /* 100-byte record, written by Save_SerializePlayerEquipment on destroy */
#define PUP_RVA_g_fMenuTask              0xE94FD8  /* HUD; Player_ClearEquippedToolSprites marks its tool sprites */

#define PUP_RVA_Player_CreatePlayerActorTask      0x164980  /* (parent task) -> fills first free g_playerActor slot */
#define PUP_RVA_Player_DestroyPlayerActorTask     0x164FE0  /* (actor) zeroes g_playerActor[inner+8], frees */
#define PUP_RVA_Actor_PreTickFrameCleanupAndDecay 0x9FC90   /* (actor) default actor pre-tick */
#define PUP_RVA_Actor_SyncSceneNodeTransformAndAnim 0xA0F60 /* (actor) world pos/facing/scale -> node, ticks anim */
#define PUP_RVA_Actor_ApplyAnimArchiveToWidget    0x1B6390  /* (model, archive) bind clip, time = 0 */
#define PUP_RVA_nsFileArchive_Load                0x241A50  /* (file index, flags 0x40, -, -) -> data, refcounted */
#define PUP_RVA_nsFileArchive_Release             0x241B80  /* (file index, 0) */
#define PUP_RVA_Resource_AttachToTask             0x9F100   /* (actor, file index, 1 = skinned model) */
/* held models and the carried item (DESIGN.md section 7) */
#define PUP_RVA_Actor_EquipStartingItemByNpcParam 0xD4630   /* (actor, item id, 0.0f, slot or NULL, 0.0f) -> equip task; the visual half of Player_OnEquipChanged */
#define PUP_RVA_Item_SpawnVisualTask              0xE9A20   /* (parent task, 28-byte item record) -> "item" task (icon sprite actor) */
#define PUP_RVA_CarriedItem_TickSpriteFollowCarrier 0xEC520 /* node +136 callback of a carried item (stored, not called) */
#define PUP_RVA_Cloth_RenderSegmented             0xEC8E0   /* node +144 callback of a carried item (stored, not called) */
#define PUP_RVA_g_itemDiscoveredBitset            0xE94110  /* u32[]; Item_SpawnVisualTask sets the bit of ids 1025..1082 (save data) */
/* mount seating (Player_BeginMountTransitionAndInstallTickAndAnchor +0xA4B70 installs it on the rider's node) */
#define PUP_RVA_Sprite_RecomputeBillboardBasisFromAnchorMatrix 0xA4FC0 /* node +128 callback (stored, not called): node
                                                     transform = (node+152)->+0x108 mount's signal slot +160 matrix / +196 pos */
/* blob shadows (DESIGN.md section 7, "Shadows"): Actor_SyncSceneNodeTransformAndAnim calls
 * Actor_ShouldDrawShadowThisTick, which appends the actor to the "shadow" task's list; that task's tick
 * (ShadowTask_Tick +0x17D2D0, task class 2) empties it each frame and ShadowTask_PerSpriteCallback
 * (+0x17D2E0) draws one blob per entry. While the pool's pause level is >= 3 (the quick menu sets 3)
 * the list is not emptied, so an actor that keeps ticking adds itself again every frame (up to 32 stacked
 * blobs = a dark shadow). The game's own class-3 actor, the player, skips its whole post-tick then. */
#define PUP_RVA_g_shadowTaskWorkBuf      0xE95D00  /* work* of the "shadow" task (Game_BootMainWorld; NULLed by its
                                                     destroy ShadowTask_Render +0x17D220): u16 count, Actor_t*[32] at +0x20 */
#define PUP_RVA_Actor_ShouldDrawShadowThisTick 0x17D1C0
#define SH_COUNT            0x00   /* u16 */
#define SH_LIST             0x20   /* Actor_t*[SH_MAX]; a NULL entry is skipped by the draw */
#define SH_MAX              32

/* minimap markers (DESIGN.md section 7, "Minimap"): an icon widget per puppet, built like
 * MiniMap_BuildInitialIcons (+0x139160) builds the party icons and placed like Minimap_UpdateNpcIcons
 * (+0x13C680) places them */
#define PUP_RVA_g_minimapTask            0xE95C50  /* Task_t* (Game_BootMainWorld; NULLed by its destroy, MiniMap_Render +0x13C630) */
#define PUP_RVA_g_minimapLerpTable       0x4C6AC8  /* float[], indexed by work +920 (expanded-view transition) */
#define PUP_RVA_Sprite_SpawnFromItemId   0x2441E0  /* (parent task, u32 args[5] {icon, 0, x, y, flags}, 0) -> widget (obj_task work) */
#define PUP_RVA_UI_SetWidgetPosition     0x244850  /* (widget, x, y) in the minimap's 1280-wide layout units */
#define PUP_RVA_Sprite_RetargetToItemId  0x2442F0  /* (widget, icon, 0, 0) */
#define PUP_RVA_Sprite_ResyncZOrder      0x1BD7C0  /* (sprite) */

/* first bytes of each function we call or store (checked once by puppet_install) */
static const struct { uint32_t rva; uint8_t n; uint8_t b[16]; const char *name; } s_sig[] = {
    { PUP_RVA_Player_CreatePlayerActorTask,       10, {0x41,0x56,0x48,0x83,0xEC,0x40,0xB2,0x3E,0xE8,0x43}, "Player_CreatePlayerActorTask" },
    { PUP_RVA_Player_DestroyPlayerActorTask,      10, {0x48,0x89,0x5C,0x24,0x08,0x57,0x48,0x83,0xEC,0x20}, "Player_DestroyPlayerActorTask" },
    { PUP_RVA_Actor_PreTickFrameCleanupAndDecay,  10, {0x48,0x89,0x5C,0x24,0x18,0x48,0x89,0x74,0x24,0x20}, "Actor_PreTickFrameCleanupAndDecay" },
    { PUP_RVA_Actor_SyncSceneNodeTransformAndAnim,10, {0x40,0x55,0x56,0x57,0x48,0x8D,0x6C,0x24,0xE0,0x48}, "Actor_SyncSceneNodeTransformAndAnim" },
    { PUP_RVA_Actor_ApplyAnimArchiveToWidget,     10, {0x48,0x85,0xC9,0x0F,0x84,0x6B,0x03,0x00,0x00,0x55}, "Actor_ApplyAnimArchiveToWidget" },
    { PUP_RVA_nsFileArchive_Load,                 10, {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x6C,0x24,0x10}, "nsFileArchive_Load" },
    { PUP_RVA_nsFileArchive_Release,              10, {0x40,0x53,0x57,0x41,0x56,0x48,0x83,0xEC,0x40,0x48}, "nsFileArchive_Release" },
    { PUP_RVA_Resource_AttachToTask,              10, {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x74,0x24,0x10}, "Resource_AttachToTask" },
    { PUP_RVA_Actor_EquipStartingItemByNpcParam,  16, {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x6C,0x24,0x10,0x48,0x89,0x74,0x24,0x18,0x57}, "Actor_EquipStartingItemByNpcParam" },
    { PUP_RVA_Item_SpawnVisualTask,               10, {0x40,0x56,0x41,0x56,0x48,0x83,0xEC,0x28,0x4C,0x8B}, "Item_SpawnVisualTask" },
    { PUP_RVA_CarriedItem_TickSpriteFollowCarrier,16, {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x74,0x24,0x10,0x57,0x48,0x83,0xEC,0x70,0x48}, "CarriedItem_TickSpriteFollowCarrier" },
    { PUP_RVA_Cloth_RenderSegmented,              10, {0x41,0x54,0x41,0x56,0x41,0x57,0x48,0x81,0xEC,0x00}, "Cloth_RenderSegmented" },
    { PUP_RVA_Sprite_RecomputeBillboardBasisFromAnchorMatrix, 16, {0x48,0x89,0x5C,0x24,0x10,0x48,0x89,0x6C,0x24,0x18,0x57,0x48,0x81,0xEC,0xA0,0x00}, "Sprite_RecomputeBillboardBasisFromAnchorMatrix" },
};

/* the minimap markers' functions: a mismatch turns only the markers off */
static const struct { uint32_t rva; uint8_t n; uint8_t b[16]; const char *name; } s_mmSig[] = {
    { PUP_RVA_Sprite_SpawnFromItemId,  16, {0x48,0x89,0x74,0x24,0x10,0x57,0x48,0x83,0xEC,0x20,0x0F,0xBF,0x81,0xD0,0x00,0x00}, "Sprite_SpawnFromItemId" },
    { PUP_RVA_UI_SetWidgetPosition,    16, {0x48,0x89,0x5C,0x24,0x08,0x57,0x48,0x83,0xEC,0x30,0x69,0xD2,0xB0,0x04,0x00,0x00}, "UI_SetWidgetPosition" },
    { PUP_RVA_Sprite_RetargetToItemId, 16, {0x48,0x85,0xC9,0x0F,0x84,0x4A,0x04,0x00,0x00,0x55,0x57,0x41,0x54,0x41,0x56,0x48}, "Sprite_RetargetToItemId" },
    { PUP_RVA_Sprite_ResyncZOrder,     12, {0x40,0x53,0x48,0x83,0xEC,0x20,0x83,0x39,0x01,0x48,0x8B,0xD9}, "Sprite_ResyncZOrder" },
};

/* the shadow list layout, read from Actor_ShouldDrawShadowThisTick: the global load (rel32 -> +0xE95D00),
 * the 32-entry cap and the append at +0x20; a mismatch only turns the shadow handling off */
static const struct { uint32_t rva; uint8_t n; uint8_t b[16]; const char *name; } s_shSig[] = {
    { PUP_RVA_Actor_ShouldDrawShadowThisTick,        10, {0x48,0x89,0x5C,0x24,0x08,0x57,0x48,0x83,0xEC,0x20}, "Actor_ShouldDrawShadowThisTick" },
    { PUP_RVA_Actor_ShouldDrawShadowThisTick + 0x0A,  7, {0x48,0x8B,0x1D,0x2F,0x8B,0xD1,0x00}, "Actor_ShouldDrawShadowThisTick (list load)" },
    { PUP_RVA_Actor_ShouldDrawShadowThisTick + 0x19,  6, {0x66,0x83,0x3B,0x20,0x73,0x31}, "Actor_ShouldDrawShadowThisTick (cap)" },
    { PUP_RVA_Actor_ShouldDrawShadowThisTick + 0x45, 11, {0x0F,0xB7,0x03,0x48,0x89,0x7C,0xC3,0x20,0x66,0xFF,0x03}, "Actor_ShouldDrawShadowThisTick (append)" },
};
static int s_shOk;   /* s_shSig matched */

/* PST_STUNNED (glove grabs): a mismatch only leaves the flag off */
#define PUP_RVA_Npc_IsBusyOrInaccessible 0xA6AB0   /* (actor) -> char: hurt, knocked about, KO, carried */
static const uint8_t s_busySig[10] = {0x48,0x8B,0x01,0x48,0x8B,0x48,0x38,0x48,0x8D,0x05};
static int s_busyOk;

/* ---------------------------------------------------------------- struct offsets */
#define P_TASK_FLAGS        0x20   /* Task_t: 0x100 kill */
#define P_TASK_PRE_TICK     0x30
#define P_TASK_TICK         0x38   /* must stay non-NULL or the scheduler skips pre/post too */
#define P_TASK_POST_TICK    0x40
#define P_TASK_DESTROY      0x50   /* called as (work_buffer, ...) by Task_RunChainDestroyPhase */

#define A_TASK              0x000
#define A_STATUS_FLAGS      0x010  /* bit 0x1 = player */
#define A_NODE              0x018  /* scene node (= model for players) */
#define A_MODEL             0x020  /* MCModel (GfxCtrNode_t, type 1) */
#define A_CB_ANIM_END       0x048  /* Player_AnimEndTransition; called by outfit swaps and others */
#define A_Z                 0x050  /* height_off_z */
#define A_X                 0x058
#define A_Y                 0x05C
#define A_DEPTH             0x060  /* pos_z */
#define A_SCALE_X           0x088  /* x, y, z Q12 */
#define A_FACING            0x09C  /* u16 facing_yaw */
#define A_MODEL_YAW         0x0A2  /* u16 */
#define A_TILE_X            0x0CC
#define A_TILE_Y            0x0D0
#define A_STATS             0x130
#define A_INNER             0x1A8
#define A_ACTION_STATE      0x1CC
#define A_ANIM_ID           0x1D0  /* current clip archive id; released by the destructor */
#define A_MODEL_RES         0x1D8  /* attached model file index (Resource_AttachToTask latch) */
#define A_OUTFIT            0x1E8  /* u16 */
#define A_MODEL_BASE        0x220  /* u16 */
#define A_ANIM_BASE         0x222  /* u16 */
#define A_OUTFIT_BASE       0x22C  /* i32, model + 1 */
#define A_CONTROL_FLAGS     0x238  /* 0x8000000 Lest, 0x40000000 dying, 0xC0 = never culled */
#define A_MISC_FLAGS        0x23C  /* 0x4 = culled by the streaming controller */

#define I_SLOT              0x008  /* party slot index the creator chose */
#define I_ACTION_FLAGS      0x758  /* 0x40108 = input locked */

#define N_FLAGS             0x008  /* node: bit 0 hidden, bit 2 paused, bit 0x4 loop (model), 0x8 clip ended */
#define N_FLAG_MOUNTED      0x2000 /* set on the rider's node by Player_BeginMountTransitionAndInstallTickAndAnchor */
#define M_RATE              384    /* float, frames per tick */
#define M_TIME_PREV         388
#define M_TIME              392    /* float, current clip time */
#define M_FLAG_LOOP         0x4

#define A_ROOM              0x054  /* copied carrier -> carried item (Actor_TickHeldItem_FollowOrThrowOrDrop) */
#define A_PREV_POS          0x064  /* x, y, depth of the previous tick */
#define A_FACING2           0x09E  /* u16, copied carrier -> carried item while held */
#define A_HELD_ENTITY       0x108  /* carrier: the carried entity / the mount; carried item: its carrier */
#define A_SIGNAL_SLOT       0x250  /* rf3CharNodeCallBackSignalSlot (Resource_ResolveBoneNames) */
#define I_ITEM_RECORD       380    /* item actor: its 28-byte record (u16 low 11 bits = id) */

#define SF_ITEM             0x10   /* actor +0x10: entity is an item (Item_SpawnVisualTask sets 16) */
#define SF_RIDING           0x4000 /* actor +0x10: mounted (Player_BeginMountTransitionAndInstallTickAndAnchor) */

#define SS_MODEL_SECONDARY  224    /* signal slot: MCModel of held role 0 / 1 / 2 */
#define SS_MODEL_PRIMARY    232
#define SS_MODEL_TERTIARY   240
/* signal slot bone captures (rf3CharNodeCallBackSignalSlot__CalculateWorld_CaptureAttachBones +0x9E4A0 copies
 * a bone's 48-byte world matrix in only while its index is >= 0; Resource_ResolveBoneNames stores -1 for a
 * missing Bip01 name, which is every own-rig monster model) */
#define SS_HAND_L           0x10   /* L hand matrix (translation = floats 9..11, +0x34) */
#define SS_HAND_R           0x40   /* R hand matrix (translation +0x64) */
#define SS_IDX_L            0xD0   /* i32 bone index, -1 = none */
#define SS_IDX_R            0xD4
#define MTX_T               36     /* translation offset in a 48-byte matrix */
#define M_SKELETON          352    /* model -> skeleton instance */
#define SK_WORLD            32     /* -> bone world matrices, 48 B each, same space as node +80 */
#define SK_COUNT            80     /* u16 bone count */
#define NODE_TRANS          80     /* float x, y, z (render units, -y is up) */

#define STATS_HELD          178    /* u16 carried item id (1108 = carrying a non-item); Player_AttachHeldItem */
#define STATS_WEAPON        180    /* u16 primary held-model id   (Actor_EquipStartingItemByNpcParam) */
#define STATS_SHIELD        182    /* u16 secondary id, bit 15 = suppressed by dual blades (Player_OnEquipChanged) */
#define STATS_ACCESSORY     184    /* u16 tertiary id */
#define STATS_TASK_PRIMARY  248    /* "equip" Task_t* of each role (Actor_EquipStartingItemByNpcParam) */
#define STATS_TASK_SECONDARY 256
#define STATS_TASK_TERTIARY 264
#define TASK_WORK           0xB0   /* Task_t +176: work buffer */
#define A_HEIGHT            0x0AC  /* u16 body height (units) */
#define HELD_NON_ITEM       1108   /* stats +178 while carrying an actor that is no item (Player_AttachHeldItem) */
#define SF_CRATE            0x2000000 /* actor +0x10: a crate (MapEntity_InitFlagGatedTreasure +0x1512B0 sets it; chests.c draws it) */
#define SF_FURNITURE        0x200000  /* actor +0x10: furniture (TileObject_SpawnFurnitureVisualTask; grounditems.c draws it) */
#define PUP_RVA_Actor_TickHeldItem 0xEBD90 /* Actor_TickHeldItem_FollowOrThrowOrDrop: a carried entity's tick (compared) */
#define EQW_ABILITY         32     /* equip task work +32: bit 0x20000 = model forced hidden (HeldItemSpriteTask_TickMain) */
#define EQW_FORCE_HIDE      0x20000u
#define NODE_CB_ANCHOR      128    /* node callbacks, run by the draw-list walk after the tick chain: +128 rider anchor */
#define NODE_CB_TICK        136    /* scene node callbacks used by a carried item */
#define NODE_CB_RENDER      144
#define NODE_CB_OWNER       152

#define CF_LEST             0x8000000u
#define CF_DYING            0x40000000u
#define GSF_TITLE_OR_COOP   0x401000u  /* code skips gameplay while either bit is set */

/* ---------------------------------------------------------------- tuning */
#define RING                32     /* received states kept per peer */
#define INTERP_DELAY        4      /* start: render this many sender ticks behind the newest state (adaptdelay.h) */
#define DELAY_LO            1.5    /* one state per sender tick */
#define DELAY_HI            12.0
#define STALE_TICKS         90     /* no state for this long: despawn */
#define SETTLE_TICKS        10     /* field must be ready this long before a spawn */
#define TELEPORT_Q12        (64 << 12)
#define KEEP_CLIPS          16     /* extra archive refs per body so clip changes don't hit the disk */
#define MAX_BODIES          8
#define SEQ_BASE            (1u << 20)   /* multiple of RING, keeps unwrapped seqs positive */

typedef void  (__fastcall *ActorFn)(void *actor);
typedef void  (__fastcall *DestroyFn)(void *actor, void *arg);
typedef void *(__fastcall *CreateFn)(void *parent);
typedef void  (__fastcall *ApplyAnimFn)(void *model, void *archive);
typedef void *(__fastcall *LoadFn)(int index, int flags, int64_t a3, int64_t a4);
typedef void  (__fastcall *ReleaseFn)(int index, int a2);
typedef void  (__fastcall *AttachFn)(void *actor, int index, int mode);
typedef void *(__fastcall *EquipFn)(void *actor, int16_t item, float spawnTime, void *slot, float flourish);
typedef void *(__fastcall *SpawnItemFn)(void *parentTask, const void *record);

typedef struct {
    uint8_t *actor;            /* NULL = free entry */
    int      dying;            /* kill flag set, destroy not seen yet */
    uint16_t keep[KEEP_CLIPS]; /* clip ids we hold an extra reference to (released in the destroy) */
    int      nkeep;
    /* held models: what apply_equipment last built, and the three "equip" tasks it got back
     * (each stays valid while stats +248/+256/+264 still holds it: only apply_equipment changes them) */
    uint16_t eqId[3];          /* weapon, shield, accessory as received; eqValid = 0 forces a rebuild */
    int      eqValid;
    uint8_t *eqTask[3];        /* primary (+248), secondary (+256), tertiary (+264) */
    /* carried item: an "item" task (child of the body's task) linked to the body as its carrier */
    uint8_t *item;             /* its Actor_t, NULL = none (cleared by item_destroy) */
    uint16_t itemWord;         /* record word 0 it was spawned from (id | quantity << 11) */
    uint16_t itemFail;         /* id whose spawn failed (no icon); not retried */
    int      itemAnchor;       /* how the hands were found: 0 not yet, 1 hand bones, 2 top joint, 3 feet */
    /* mount: the companion puppet (companions.c) this body is seated on, NULL = not seated */
    uint8_t *mount;
    void    *savedOwner;       /* node +152 before seating */
    int      setMountedBit;    /* we set N_FLAG_MOUNTED (cleared again on unseat) */
} Body;

static DestroyFn s_itemDestroyOrig;   /* the item task's original +0x50 (j_Actor_DestroyAndFreeResources) */

typedef struct {
    PuppetState ring[RING];
    uint8_t  have[RING];
    int      any;
    uint32_t ringU[RING];      /* unwrapped seq of each ring entry */
    uint16_t newest;           /* newest seq as received */
    uint32_t newestU;          /* newest seq, unwrapped (starts at SEQ_BASE + seq) */
    uint32_t rxTick;           /* s_tick of the newest state */
    double   play;             /* playback clock in unwrapped seq units */
    int      playValid;
    AdaptDelay ad;             /* how far behind the newest state it plays (kept across restarts) */
    int      body;             /* index into s_body, -1 = none */
    uint16_t room;             /* room the body was spawned in */
    int      animDirty;        /* reapply the clip (new model) */
    int      hide;             /* sender hidden, or a scene runs here */
    uint32_t spawnFails;
    uint8_t *mountWant;        /* companions.c: this peer's mount puppet (puppet_set_mount), NULL = none */
    uint8_t  carrier;          /* PuppetState.carrier of the state shown (player or tracked monster) */
    uint16_t carrierGen;       /* v5: generation of a monster carrier (stored in PuppetState.mount_char) */
    uint16_t lifted;           /* PuppetState.lifted of the state shown */
} Peer;

static int      s_ok;              /* puppet_install passed */
static uint32_t s_tick;
static uint16_t s_capSeq;

/* Throw clips (DESIGN.md section 7, "Throws"). Player_TickThrowAction_BranchOnHeldFlagsAndScene
 * (+0x172890) starts a throw of the held item like any other state change: Actor_ClearCurrentAnimAndReset,
 * action state 20 and clip anim base + 19 (00_020_set) for an item, state 168 and clip anim base + 167
 * for a held actor with +0x10 bit 4; the release (Item_ApplyThrowVelocity) is on the first tick of
 * Player_TickThrowItem (+0x172CC0). So PuppetState.anim / action_state carry it and apply_anim binds
 * it like any clip. Both ends log the first throws of a session, so an in-game report can tell a clip
 * that never left the thrower from one the watcher did not bind. */
#define THROW_CLIP_ITEM   19
#define THROW_CLIP_ACTOR  167
#define THROW_LOG_MAX     12
static int s_throwLogs;
static int is_throw_clip(uint32_t clip, uint16_t base)
{
    return base && clip > base && (clip - base == THROW_CLIP_ITEM || clip - base == THROW_CLIP_ACTOR);
}
static int      s_readyTicks;
static Peer     s_peer[PUPPET_MAX_PEERS + 1];
static Body     s_body[MAX_BODIES];

static void **party(void)      { return (void **)RF4(PUP_RVA_g_playerActor); }
static void **partyInner(void) { return (void **)RF4(PUP_RVA_g_partyInner); }
static uint32_t gsf(void)      { return RF4V(uint32_t, PUP_RVA_g_globalGameStateFlags); }
static uint16_t room_id(void)  { return RF4V(uint16_t, PUP_RVA_g_currentRoomId); }

#define AT(T, p, off) (*(T *)((uint8_t *)(p) + (off)))

/* A loaded world, the local body exists, the map is not being (un)loaded. */
static int world_ok(void)
{
    return party()[0] && RF4V(void *, PUP_RVA_g_currentMapTask)
        && !(gsf() & (GSF_ARRIVING | GSF_TITLE_OR_COOP));
}
/* ... and no fade (map exits, sleep, events): bodies exist only in a settled field. */
static int field_ok(void) { return world_ok() && !(gsf() & GSF_FADE); }
/* A scene of this PC's own (not a plain talk) hides the other players here, except while this player waits in a
 * bed it chose for the others (bedwait, sleep.h sleep_scene_hides_others: the bed scene counted as a cutscene) */
static int own_scene(void) { return sleep_scene_hides_others(mp_local_scene(0), sleep_bed_waiting()); }

/* ---------------------------------------------------------------- body bookkeeping */

static Body *body_of(void *actor)
{
    int i;
    for (i = 0; i < MAX_BODIES; i++) if (actor && s_body[i].actor == actor) return &s_body[i];
    return NULL;
}

/* Rider seating, what Player_BeginMountTransitionAndInstallTickAndAnchor does to the rider's actor and
 * node (minus its tick, clip and HUD parts): the draw-list walk (after the tick chain) calls node +128 =
 * Sprite_RecomputeBillboardBasisFromAnchorMatrix(node), which reads (node+152)->+0x108 (the mount),
 * requires +0x10 bit 0x4000, and writes the node's basis and translation from the mount's signal slot
 * (+0x250) seat matrix (+160) and position (+196). It clears node +128 itself when either is gone. */
static void unseat(Body *b)
{
    uint8_t *a = b->actor, *node;
    if (!b->mount) return;
    if (a) {
        node = AT(uint8_t *, a, A_NODE);
        if (AT(uint8_t *, a, A_HELD_ENTITY) == b->mount) AT(void *, a, A_HELD_ENTITY) = NULL;
        AT(uint32_t, a, A_STATUS_FLAGS) &= ~SF_RIDING;
        if (node) {
            if (AT(void *, node, NODE_CB_ANCHOR) == RF4(PUP_RVA_Sprite_RecomputeBillboardBasisFromAnchorMatrix))
                AT(void *, node, NODE_CB_ANCHOR) = NULL;
            if (AT(void *, node, NODE_CB_OWNER) == (void *)a) AT(void *, node, NODE_CB_OWNER) = b->savedOwner;
            if (b->setMountedBit) AT(uint32_t, node, N_FLAGS) &= ~N_FLAG_MOUNTED;
        }
    }
    b->mount = NULL;
    b->savedOwner = NULL;
    b->setMountedBit = 0;
    mp_log("puppet: rider unseated");
}

static void seat(Body *b, uint8_t *mount)
{
    uint8_t *a = b->actor, *node = a ? AT(uint8_t *, a, A_NODE) : NULL;
    if (b->mount == mount) return;
    unseat(b);
    if (!a || !node || !mount || !AT(void *, mount, A_SIGNAL_SLOT)) return;   /* no seat transform: stays hidden */
    if (AT(void *, a, A_HELD_ENTITY)) return;                                /* never overwrite a link we did not make */
    b->savedOwner = AT(void *, node, NODE_CB_OWNER);
    b->setMountedBit = !(AT(uint32_t, node, N_FLAGS) & N_FLAG_MOUNTED);
    AT(void *, a, A_HELD_ENTITY) = mount;
    AT(uint32_t, a, A_STATUS_FLAGS) |= SF_RIDING;
    AT(void *, node, NODE_CB_OWNER) = a;
    AT(uint32_t, node, N_FLAGS) |= N_FLAG_MOUNTED;
    AT(void *, node, NODE_CB_ANCHOR) = RF4(PUP_RVA_Sprite_RecomputeBillboardBasisFromAnchorMatrix);
    b->mount = mount;
    mp_log("puppet: rider seated on char %u", AT(uint32_t, mount, 0x08));
}

static void keep_clip(Body *b, uint16_t id)
{
    int i;
    for (i = 0; i < b->nkeep; i++) if (b->keep[i] == id) return;
    if (b->nkeep == KEEP_CLIPS) {   /* evict the oldest */
        ((ReleaseFn)RF4(PUP_RVA_nsFileArchive_Release))(b->keep[0], 0);
        memmove(b->keep, b->keep + 1, sizeof b->keep[0] * (KEEP_CLIPS - 1));
        b->nkeep--;
    }
    ((LoadFn)RF4(PUP_RVA_nsFileArchive_Load))(id, 0x40, 0, 0);
    b->keep[b->nkeep++] = id;
}

/* ---------------------------------------------------------------- shadows */

static uint8_t *shadow_list(void)
{
    return s_shOk ? RF4V(uint8_t *, PUP_RVA_g_shadowTaskWorkBuf) : NULL;
}

void puppet_sync_node(void *actor, int shadow)
{
    uint8_t *sh = shadow_list();
    unsigned before = sh ? AT(uint16_t, sh, SH_COUNT) : 0, n, i;
    ((ActorFn)RF4(PUP_RVA_Actor_SyncSceneNodeTransformAndAnim))(actor);
    if (!sh || sh != shadow_list()) return;
    n = AT(uint16_t, sh, SH_COUNT);
    if (n != before + 1 || n > SH_MAX || AT(void *, sh, SH_LIST + 8 * (n - 1)) != actor) return;   /* nothing added */
    if (shadow) {                        /* keep it unless the actor is already listed (list not emptied) */
        for (i = 0; i + 1 < n; i++) if (AT(void *, sh, SH_LIST + 8 * i) == actor) break;
        if (i + 1 >= n) return;
    }
    AT(void *, sh, SH_LIST + 8 * (n - 1)) = NULL;
    AT(uint16_t, sh, SH_COUNT) = (uint16_t)(n - 1);
}

void puppet_shadow_forget(void *actor)
{
    uint8_t *sh = shadow_list();
    unsigned n, i;
    if (!sh || !actor) return;
    n = AT(uint16_t, sh, SH_COUNT);
    if (n > SH_MAX) n = SH_MAX;
    for (i = 0; i < n; i++)
        if (AT(void *, sh, SH_LIST + 8 * i) == actor) AT(void *, sh, SH_LIST + 8 * i) = NULL;
}

/* ---------------------------------------------------------------- carried by a player or monster
 * A glove grab (pvp_grab.inc) and Marionetta's attack attach the victim to a carrier on the victim's
 * PC with Actor_OnGrabbedByMount (+0xAA020); its tick Actor_TickWhileCarriedByMount (+0xAA1C0) then
 * copies the carrier's x/y/depth and sets the victim's node translation to the carrier's signal-slot
 * R hand (+0x250 -> +0x64). Only x/y/depth reach the stream, so everywhere else the victim's puppet stood
 * inside the carrier. PuppetState.carrier names either the player carrier or a shared monster id and
 * generation; each peer resolves it to the local player, tracked boss, or boss mirror and applies the same
 * R hand translation after sync. Forwarded grab-slam holds use this same follow while active. The slot is
 * written by the draw-list walk (CalculateWorld), so this is the last frame's hand, as in the game. */
int mp_player_index(void);   /* mp.c */

static uint8_t *carrier_body(int code, uint16_t gen)
{
    int me = mp_player_index(), pl = code - 1;
    if ((code & 0xF0) == PUPPET_CARRIER_MONSTER)
        return monsters_carrier_actor((uint8_t)(code & 0x0F), (uint8_t)gen);
    if (code <= 0 || pl > PUPPET_MAX_PEERS) return NULL;
    if (pl == me) return (uint8_t *)party()[0];
    return (uint8_t *)puppet_actor(pl == 0 ? me : pl);   /* on a guest the host's puppet has the guest's own index */
}

static void follow_carrier(uint8_t *a, uint8_t *node, int code, uint16_t gen)
{
    uint8_t *c = carrier_body(code, gen), *slot, *cn;
    int i;
    if (!c || c == a) return;
    for (i = 1; i <= PUPPET_MAX_PEERS; i++)   /* two bodies carrying each other (stale states): neither moves */
        if (s_peer[i].body >= 0 && s_body[s_peer[i].body].actor == c
            && carrier_body(s_peer[i].carrier, s_peer[i].carrierGen) == a) return;
    slot = AT(uint8_t *, c, A_SIGNAL_SLOT);
    if (slot && AT(int32_t, slot, SS_IDX_R) >= 0) {
        memcpy(node + NODE_TRANS, slot + SS_HAND_R + MTX_T, 12);
        return;
    }
    /* Some monster rigs have no resolved R-hand bone; keep the puppet visible at the carrier's origin. */
    cn = AT(uint8_t *, c, A_NODE);
    if (cn) memcpy(node + NODE_TRANS, cn + NODE_TRANS, 12);
}

/* ---------------------------------------------------------------- puppet task hooks */

static void __fastcall puppet_noop(void *actor) { (void)actor; }

/* pre-tick: culling relink, stale pointers, timers. The trigger-zone code inside is gated on
 * (status_equip_flags & 0x2A) == 0xA, which a player actor (9) never meets. */
static void __fastcall puppet_pretick(void *actor)
{
    ((ActorFn)RF4(PUP_RVA_Actor_PreTickFrameCleanupAndDecay))(actor);
}

/* state tick: nothing moves the puppet except puppet_tick(). */
static void __fastcall puppet_state(void *actor) { (void)actor; }

/* post-tick: only the render sync (Actor_PostTickEnvironmentalAndStatusDamage minus physics,
 * hazards, status damage and HitTask registration). */
static void __fastcall puppet_posttick(void *actor)
{
    uint8_t *a = (uint8_t *)actor, *node = AT(uint8_t *, a, A_NODE);
    if (AT(uint32_t, a, A_MISC_FLAGS) & 4) return;          /* culled this frame */
    if (!node) return;
    if (AT(uint32_t, a, A_CONTROL_FLAGS) & CF_DYING) { AT(uint32_t, node, N_FLAGS) |= 1; return; }
    puppet_sync_node(actor, 1);   /* one shadow even while the shadow list is frozen (quick menu) */
    {
        int i;
        for (i = 1; i <= PUPPET_MAX_PEERS; i++) {
            if (s_peer[i].body < 0 || s_body[s_peer[i].body].actor != a) continue;
            if (s_peer[i].hide) AT(uint32_t, node, N_FLAGS) |= 1;   /* the sync cleared it; the renderer runs after the tick */
            if (s_peer[i].carrier) follow_carrier(a, node, s_peer[i].carrier, s_peer[i].carrierGen);
        }
    }
}

/* ---------------------------------------------------------------- carried item hooks
 * The game's carried item is an "item" actor (Item_SpawnVisualTask) whose tick is
 * Actor_TickHeldItem_FollowOrThrowOrDrop: it follows the carrier but also rolls the MMIX RNG for
 * "slipped from the hand", calls Player_DecrementItemStackAfterUse on the carrier (= the LOCAL
 * equipment page for a puppet), throws, and its default post-tick registers hit volumes (pickup).
 * The puppet's item gets only the follow part; the drawn position comes from the node callback
 * CarriedItem_TickSpriteFollowCarrier (run by the draw-list walk after the tick chain): for an item it
 * hides it while the carrier's node is hidden, its control flag 0x4 is set, its +0x1CC is 24/25 or the
 * task pool's pause level (+0x18 -> +0x70) is >= 4; otherwise node translation = midpoint of the
 * carrier's signal-slot R hand (+0x64) and L hand (+0x34) translations, 8 units up (R hand only while
 * +0x1CC is 17/19). Those translations are only ever written for bones the model has, see
 * place_hands(). */

static void __fastcall item_tick(void *actor)
{
    uint8_t *a = (uint8_t *)actor, *c = AT(uint8_t *, a, A_HELD_ENTITY);
    if (!c) return;
    memcpy(a + A_PREV_POS, a + A_X, 12);
    AT(int32_t, a, A_X) = AT(int32_t, c, A_X);
    AT(int32_t, a, A_Y) = AT(int32_t, c, A_Y);
    AT(int32_t, a, A_DEPTH) = AT(int32_t, c, A_DEPTH);
    AT(int32_t, a, A_ROOM) = AT(int32_t, c, A_ROOM);
    AT(uint16_t, a, A_FACING2) = AT(uint16_t, c, A_FACING2);
    AT(uint32_t, a, A_CONTROL_FLAGS) = (AT(uint32_t, a, A_CONTROL_FLAGS) & ~4u) | (AT(uint32_t, c, A_CONTROL_FLAGS) & 4u);
}

static void __fastcall item_posttick(void *actor)
{
    if (AT(uint32_t, actor, A_MISC_FLAGS) & 4) return;
    /* no shadow: Actor_ShouldDrawShadowThisTick skips a carried item by its tick
     * (Actor_IsCurrentTickHeldItem), which this item does not run */
    if (AT(void *, actor, A_NODE)) puppet_sync_node(actor, 0);
}

/* the item task's destroy: forget it, then the original (Actor_DestroyAndFreeResources) */
static void __fastcall item_destroy(void *actor, void *arg)
{
    int i;
    for (i = 0; i < MAX_BODIES; i++) if (s_body[i].item == actor) { s_body[i].item = NULL; s_body[i].itemWord = 0; }
    puppet_shadow_forget(actor);
    if (s_itemDestroyOrig) s_itemDestroyOrig(actor, arg);
}

/* unlink and kill the body's carried item (it is destroyed in the next destroy phase) */
static void drop_item(Body *b)
{
    uint8_t *it = b->item, *task, *node;
    if (!it) return;
    AT(void *, it, A_HELD_ENTITY) = NULL;
    node = AT(uint8_t *, it, A_NODE);
    if (node) {
        AT(void *, node, NODE_CB_TICK) = NULL;
        AT(void *, node, NODE_CB_RENDER) = NULL;
        AT(uint32_t, node, N_FLAGS) |= 1;
    }
    task = AT(uint8_t *, it, A_TASK);
    if (task) AT(uint32_t, task, P_TASK_FLAGS) |= 0x100;
    mp_log("puppet: carried item %u put away", b->itemWord & 0x7FF);
    b->item = NULL;
    b->itemWord = 0;
    b->itemAnchor = 0;
}

/* destroy: Player_DestroyPlayerActorTask zeroes g_playerActor[inner+8] (a companion's slot, or
 * nothing), Actor_DestroyAndFreeResources runs Save_SerializePlayerEquipment (writes the puppet's
 * stats into the LOCAL player's 100-byte record) and Player_ClearEquippedToolSprites marks the
 * HUD's tool sprites. Snapshot and restore all three around the original. The held-model "equip"
 * tasks and the carried item are children of the body's task and go with it. */
static void __fastcall puppet_destroy(void *actor, void *arg)
{
    void *pa[3], *pi[3], *menu;
    uint8_t rec[100];
    Body *b = body_of(actor);
    int i;
    if (b) { drop_item(b); unseat(b); }
    puppet_shadow_forget(actor);   /* a frozen list would draw from the freed actor */
    puppet_dizzy_forget(actor);    /* stunfx: its chicks die with its task */
    pvp_actor_gone(actor);         /* its ch7 volume out of the hit pool; this player let go if it carried it */
    memcpy(pa, party(), sizeof pa);
    memcpy(pi, partyInner(), sizeof pi);
    memcpy(rec, RF4(PUP_RVA_g_playerEquipmentBonus), sizeof rec);
    menu = RF4V(void *, PUP_RVA_g_fMenuTask);
    RF4V(void *, PUP_RVA_g_fMenuTask) = NULL;
    ((DestroyFn)RF4(PUP_RVA_Player_DestroyPlayerActorTask))(actor, arg);
    RF4V(void *, PUP_RVA_g_fMenuTask) = menu;
    memcpy(RF4(PUP_RVA_g_playerEquipmentBonus), rec, sizeof rec);
    memcpy(partyInner(), pi, sizeof pi);
    memcpy(party(), pa, sizeof pa);
    if (b) {
        for (i = 0; i < b->nkeep; i++) ((ReleaseFn)RF4(PUP_RVA_nsFileArchive_Release))(b->keep[i], 0);
        for (i = 1; i <= PUPPET_MAX_PEERS; i++) if (s_peer[i].body == (int)(b - s_body)) s_peer[i].body = -1;
        memset(b, 0, sizeof *b);
    }
    mp_log("puppet: body destroyed");
}

/* ---------------------------------------------------------------- spawn / despawn */

static uint8_t *spawn_body(const PuppetState *s)
{
    void **pa = party(), **pi = partyInner();
    void *beforeA[3], *beforeI[3];
    uint8_t rec[100], *a = NULL, *task, *inner;
    int k, idx = -1, stash = 0;
    Body *b = NULL;

    for (k = 0; k < MAX_BODIES; k++) if (!s_body[k].actor) { b = &s_body[k]; break; }
    if (!b)   /* only if destroys were never seen (world teardown): drop a dying entry, leaking its clip refs */
        for (k = 0; k < MAX_BODIES; k++) if (s_body[k].dying) { b = &s_body[k]; memset(b, 0, sizeof *b); break; }
    if (!b) return NULL;
    memcpy(beforeA, pa, sizeof beforeA);
    memcpy(beforeI, pi, sizeof beforeI);
    memcpy(rec, RF4(PUP_RVA_g_playerEquipmentBonus), sizeof rec);
    /* the creator takes the first NULL of g_playerActor[0..2] and writes index 3 (= the inner
     * array) when all are full, so make sure slot 2 is free for the duration of the call */
    if (pa[1] && pa[2]) { pa[2] = NULL; pi[2] = NULL; stash = 1; }
    ((CreateFn)RF4(PUP_RVA_Player_CreatePlayerActorTask))(RF4V(void *, PUP_RVA_g_gameMainTask));
    for (k = 1; k < 3; k++) if (pa[k] && pa[k] != (stash && k == 2 ? NULL : beforeA[k])) { idx = k; break; }
    if (idx > 0) a = (uint8_t *)pa[idx];
    /* out of the party again: companions keep their slots, party loops never see the puppet */
    memcpy(pa, beforeA, sizeof beforeA);
    memcpy(pi, beforeI, sizeof beforeI);
    memcpy(RF4(PUP_RVA_g_playerEquipmentBonus), rec, sizeof rec);
    if (!a) { mp_log("puppet: create failed (no new party slot entry)"); return NULL; }
    task = AT(uint8_t *, a, A_TASK);
    inner = AT(uint8_t *, a, A_INNER);
    if (!task) { mp_log("puppet: created actor has no task"); return NULL; }

    AT(void *, task, P_TASK_PRE_TICK)  = (void *)puppet_pretick;
    AT(void *, task, P_TASK_TICK)      = (void *)puppet_state;
    AT(void *, task, P_TASK_POST_TICK) = (void *)puppet_posttick;
    AT(void *, task, P_TASK_DESTROY)   = (void *)puppet_destroy;
    AT(void *, a, A_CB_ANIM_END)       = (void *)puppet_noop;
    if (inner) AT(uint32_t, inner, I_ACTION_FLAGS) |= 0x40108;   /* input locked, in case player code runs */

    AT(int32_t, a, A_X) = s->x;
    AT(int32_t, a, A_Y) = s->y;
    AT(int32_t, a, A_Z) = s->z;
    AT(uint16_t, a, A_FACING) = s->facing;
    AT(uint16_t, a, A_FACING2) = s->facing;
    memcpy(a + A_PREV_POS, a + A_X, 12);

    memset(b, 0, sizeof *b);
    b->actor = a;
    mp_log("puppet: body spawned (creator used slot %d, restored), room %u, model %u",
           idx, (unsigned)room_id(), AT(uint32_t, a, A_MODEL_RES));
    return a;
}

static void despawn_peer(Peer *p, const char *why)
{
    Body *b;
    if (p->body < 0) return;
    b = &s_body[p->body];
    p->body = -1;
    unseat(b);
    if (b->actor && !b->dying) {
        uint8_t *task = AT(uint8_t *, b->actor, A_TASK);
        if (task) AT(uint32_t, task, P_TASK_FLAGS) |= 0x100;   /* kill; puppet_destroy runs later */
        b->dying = 1;
        mp_log("puppet: body despawned (%s)", why);
    }
}

/* ---------------------------------------------------------------- appearance + animation */

static void apply_appearance(Peer *p, uint8_t *a, const PuppetState *s)
{
    uint32_t cf = AT(uint32_t, a, A_CONTROL_FLAGS);
    if (s->scale) AT(int32_t, a, A_SCALE_X) = AT(int32_t, a, A_SCALE_X + 4) = AT(int32_t, a, A_SCALE_X + 8) = s->scale;
    if (!s->model_res || s->model_res >= 0x8000 || s->model_res == AT(uint32_t, a, A_MODEL_RES)) return;
    if (!charmodel_is_model_file(s->model_res)) return;   /* a texture row would crash Resource_AttachToTask */
    AT(uint32_t, a, A_CONTROL_FLAGS) = (s->flags & PST_LEST) ? (cf | CF_LEST) : (cf & ~CF_LEST);
    if (s->model_base) AT(uint16_t, a, A_MODEL_BASE) = s->model_base;
    if (s->anim_base) AT(uint16_t, a, A_ANIM_BASE) = s->anim_base;
    if (s->outfit_base) AT(int32_t, a, A_OUTFIT_BASE) = s->outfit_base;
    AT(uint16_t, a, A_OUTFIT) = s->outfit;
    /* what Actor_ApplyNpcOutfitVariant does at runtime (detach + build the new model) */
    ((AttachFn)RF4(PUP_RVA_Resource_AttachToTask))(a, s->model_res, 1);
    p->animDirty = 1;
    mp_log("puppet: model -> %u (%s, outfit %u)", s->model_res, (s->flags & PST_LEST) ? "Lest" : "Frey", s->outfit);
}

static void apply_anim(Peer *p, Body *b, uint8_t *a, const PuppetState *s, float t)
{
    uint8_t *model = AT(uint8_t *, a, A_MODEL);
    uint32_t cur = AT(uint32_t, a, A_ANIM_ID);
    float rate = s->anim_rate_q8 / 256.0f;
    if (!model) return;
    if (s->anim && s->anim < 0x8000 && (s->anim != cur || p->animDirty) && charmodel_is_clip_file(s->anim)) {
        /* load the new clip before releasing the old one, so a shared archive never drops to 0 refs */
        void *arc = ((LoadFn)RF4(PUP_RVA_nsFileArchive_Load))(s->anim, 0x40, 0, 0);
        if (arc) {
            AT(uint32_t, a, A_ANIM_ID) = s->anim;
            ((ApplyAnimFn)RF4(PUP_RVA_Actor_ApplyAnimArchiveToWidget))(model, arc);
            if (cur) ((ReleaseFn)RF4(PUP_RVA_nsFileArchive_Release))((int)cur, 0);
            keep_clip(b, s->anim);
        }
        if (is_throw_clip(s->anim, s->anim_base) && s_throwLogs < THROW_LOG_MAX) {
            s_throwLogs++;
            mp_log("puppet: throw clip %u (state %u) %s on a puppet", s->anim, s->action_state, arc ? "shown" : "could not be loaded");
        }
        p->animDirty = 0;
    } else if (s->anim != cur && is_throw_clip(s->anim, s->anim_base) && s_throwLogs < THROW_LOG_MAX) {
        s_throwLogs++;
        mp_log("puppet: throw clip %u (state %u) not shown: not a clip file", s->anim, s->action_state);
    }
    AT(int32_t, a, A_ACTION_STATE) = s->action_state;
    if (s->flags & PST_ANIM_LOOP) AT(uint32_t, model, N_FLAGS) |= M_FLAG_LOOP;
    else AT(uint32_t, model, N_FLAGS) &= ~M_FLAG_LOOP;
    /* Sprite_Tick3DAnimations_Type1 (run by the sync in our post-tick) adds the rate and samples,
     * so pre-subtract it: the drawn pose is exactly time t. A zero rate skips sampling entirely. */
    if (rate == 0.0f) rate = 1.0f / 1024;
    AT(float, model, M_RATE) = rate;
    AT(float, model, M_TIME) = ng_clip_time(t) - rate;   /* secgame: never a received NaN */
}

/* ---------------------------------------------------------------- held models + carried item */

static const int s_taskOff[3]  = { STATS_TASK_PRIMARY, STATS_TASK_SECONDARY, STATS_TASK_TERTIARY };
static const int s_slotOff[3]  = { SS_MODEL_PRIMARY, SS_MODEL_SECONDARY, SS_MODEL_TERTIARY };
static const uint8_t s_hideBit[3] = { PEQ_HIDE_PRIMARY, PEQ_HIDE_SECONDARY, PEQ_HIDE_TERTIARY };

/* Rebuild the body's held models from (weapon, shield, accessory) = the sender's stats +180/+182/+184.
 * Player_OnEquipChanged is not used: it also runs Actor_RecomputeStats (the puppet's item pages are
 * the LOCAL player's), sets tool charge fields and calls Player_LoadEquippedToolSprites /
 * Player_ClearEquippedToolSprites (the HUD's tool icons). Its visual half is
 * Actor_EquipStartingItemByNpcParam, which spawns each model as an "equip" child task of the body's
 * task, linked to the body's signal slot (hand / head bones). The slot argument is NULL: it only
 * feeds Item_ComputeStats -> work +32, and the one visible bit of that (0x20000, hidden) is mirrored
 * from the sender each tick instead. */
static void apply_equipment(Body *b, uint8_t *a, const PuppetState *s)
{
    uint8_t *stats = AT(uint8_t *, a, A_STATS), *slot = AT(uint8_t *, a, A_SIGNAL_SLOT);
    EquipFn equip = (EquipFn)RF4(PUP_RVA_Actor_EquipStartingItemByNpcParam);
    uint16_t want[3];
    int k;
    if (!stats || !slot) return;
    want[0] = s->weapon & 0x7FFF; want[1] = s->shield; want[2] = s->accessory & 0x7FFF;
    /* secgame: Actor_EquipStartingItemByNpcParam reads g_itemDatabase->metadata[id & 0x7FFF] unchecked */
    for (k = 0; k < 3; k++) if ((want[k] & 0x7FFF) >= NG_ITEM_IDS) want[k] = 0;
    if (!b->eqValid || memcmp(want, b->eqId, sizeof want)) {
        /* what the default case of Actor_EquipStartingItemByNpcParam does: kill all three models */
        for (k = 0; k < 3; k++) {
            uint8_t *t = AT(uint8_t *, stats, s_taskOff[k]);
            if (t) AT(uint32_t, t, P_TASK_FLAGS) |= 0x100;
            AT(void *, stats, s_taskOff[k]) = NULL;
            AT(void *, slot, s_slotOff[k]) = NULL;
        }
        AT(uint16_t, stats, STATS_WEAPON) = AT(uint16_t, stats, STATS_SHIELD) = AT(uint16_t, stats, STATS_ACCESSORY) = 0;
        /* the order Actor_ReapplyEquipmentAndRecomputeStats uses: weapon, shield, accessory */
        if (want[0]) equip(a, (int16_t)want[0], 0.0f, NULL, 0.0f);   /* dual blades (25/26) spawn primary + secondary */
        if (want[1] & 0x8000) AT(uint16_t, stats, STATS_SHIELD) = want[1];   /* suppressed by dual blades: no model */
        else if (want[1]) equip(a, (int16_t)want[1], 0.0f, NULL, 0.0f);
        if (want[2]) equip(a, (int16_t)want[2], 0.0f, NULL, 0.0f);
        for (k = 0; k < 3; k++) b->eqTask[k] = AT(uint8_t *, stats, s_taskOff[k]);
        memcpy(b->eqId, want, sizeof want);
        b->eqValid = 1;
        mp_log("puppet: held models -> weapon %u shield %u%s accessory %u (tasks %d%d%d)",
               want[0], want[1] & 0x7FFF, (want[1] & 0x8000) ? " (suppressed)" : "", want[2],
               b->eqTask[0] != NULL, b->eqTask[1] != NULL, b->eqTask[2] != NULL);
    }
    /* mirror the sender's per-model hidden bit (HeldItemSpriteTask_TickMain hides a model whose work
     * +32 has 0x20000, every tick) */
    for (k = 0; k < 3; k++) {
        uint8_t *t = b->eqTask[k], *w;
        if (!t || AT(uint8_t *, stats, s_taskOff[k]) != t) continue;
        w = AT(uint8_t *, t, TASK_WORK);
        if (!w) continue;
        if (s->equip_hide & s_hideBit[k]) AT(uint32_t, w, EQW_ABILITY) |= EQW_FORCE_HIDE;
        else AT(uint32_t, w, EQW_ABILITY) &= ~EQW_FORCE_HIDE;
    }
}

/* What Player_AttachHeldItem + Actor_BeginCarryingHeldEntityWithCloth do to link an item to a
 * carrier, minus: the carrier's state change, the old item being dropped into the world, the equipment
 * page slot 0 write, the pickup sound (ItemFx_PlayDeliveredToContainerById) and the follow tick.
 * `word` is the item record's first u16 (id in bits 0..10, quantity in 11..15: Cloth_RenderSegmented
 * draws one extra icon layer per unit above 1, as for the sender). */
static void apply_carried(Body *b, uint8_t *a, uint16_t word)
{
    uint8_t rec[32], *task, *it, *node, *ptask = AT(uint8_t *, a, A_TASK);
    uint32_t *disc, discSave = 0;
    uint16_t id = word & 0x7FF;
    if (id >= NG_ITEM_IDS) id = 0;   /* secgame: no row in the item tables (nor in the discovered bitset below); shows nothing, as before */
    if (!id) word = 0;
    if (word == b->itemWord && (word == 0 || b->item)) return;
    if (b->item && id == (b->itemWord & 0x7FF)) {   /* only the quantity changed (a unit used): the record */
        AT(uint16_t, b->item, I_ITEM_RECORD) = word;  /* word Cloth_RenderSegmented reads, as the sender's */
        b->itemWord = word;
        return;
    }
    if (b->item) drop_item(b);
    b->itemWord = 0;
    b->itemAnchor = 0;
    if (!id || id == b->itemFail || !ptask) return;
    memset(rec, 0, sizeof rec);
    *(uint16_t *)rec = word;
    /* Item_SpawnVisualTask marks ids 1025..1082 as discovered in the save buffer: undo that */
    disc = (uint32_t *)RF4(PUP_RVA_g_itemDiscoveredBitset) + (id >> 5);
    discSave = *disc;
    task = (uint8_t *)((SpawnItemFn)RF4(PUP_RVA_Item_SpawnVisualTask))(ptask, rec);
    *disc = discSave;
    if (!task) { b->itemFail = id; return; }
    it = AT(uint8_t *, task, TASK_WORK);
    node = it ? AT(uint8_t *, it, A_NODE) : NULL;
    if (!it || !node) {   /* ids >= 0x454 have no icon */
        AT(uint32_t, task, P_TASK_FLAGS) |= 0x100;
        b->itemFail = id;
        mp_log("puppet: carried item %u has no icon; not shown", id);
        return;
    }
    if (!s_itemDestroyOrig) s_itemDestroyOrig = AT(DestroyFn, task, P_TASK_DESTROY);
    AT(void *, task, P_TASK_TICK)      = (void *)item_tick;
    AT(void *, task, P_TASK_POST_TICK) = (void *)item_posttick;
    AT(void *, task, P_TASK_DESTROY)   = (void *)item_destroy;
    AT(void *, it, A_CB_ANIM_END)      = (void *)puppet_noop;   /* was Actor_ReleaseHeldEntityAsProjectile */
    /* Actor_BeginCarryingHeldEntityWithCloth */
    AT(uint32_t, it, A_STATUS_FLAGS) &= ~0x100000u;
    AT(void *, it, A_HELD_ENTITY) = a;
    AT(int32_t, it, A_X) = AT(int32_t, a, A_X);
    AT(int32_t, it, A_Y) = AT(int32_t, a, A_Y);
    AT(int32_t, it, A_DEPTH) = AT(int32_t, a, A_DEPTH);
    memcpy(it + A_PREV_POS, it + A_X, 12);
    AT(void *, node, NODE_CB_TICK)   = RF4(PUP_RVA_CarriedItem_TickSpriteFollowCarrier);
    AT(void *, node, NODE_CB_RENDER) = RF4(PUP_RVA_Cloth_RenderSegmented);
    AT(void *, node, NODE_CB_OWNER)  = it;
    memset(it + 0x70, 0, 12);       /* velocity +112/+116/+120 */
    AT(int32_t, it, A_Z) = 0;
    {
        uint32_t cf = AT(uint32_t, it, A_CONTROL_FLAGS);
        if (AT(uint32_t, it, A_STATUS_FLAGS) & SF_ITEM) { AT(void *, it, 0x198) = NULL; cf |= 0x40; }
        AT(uint32_t, it, A_CONTROL_FLAGS) = (cf & 0xFFFFFEDBu) | 0x120u;
    }
    b->item = it;
    b->itemWord = word;
    mp_log("puppet: carrying item %u (x%u)", id, word >> 11);
}

/* CarriedItem_TickSpriteFollowCarrier places the item between the carrier's signal-slot hand
 * translations. A model without Bip01 hand bones (every own-rig monster costume: Resource_ResolveBoneNames
 * stores index -1 and CalculateWorld never writes those matrices) leaves them unset, so the item was
 * placed at whatever the fresh slot held: never a hand, never on screen. For such a body, write the
 * two hand translations ourselves each tick: the topmost skeleton joint (the joints' world matrices
 * from the last draw, the space the node translation is in; -y is up), horizontally over the feet, so
 * the callback draws the item 8 units above the body's top like the game's lifted pose. A body with
 * only an R hand gets its L hand copied from it. Nothing else reads the translations of a bone the
 * model lacks: CalculateWorld only pushes captured matrices into the held models. */
static void place_hands(Body *b)
{
    uint8_t *a = b->actor, *slot, *node, *model, *sk;
    const float *m;
    float p[3] = { 0, 0, 0 };
    int n, i, have = 0, mode;
    if (!b->item || !a) return;
    slot = AT(uint8_t *, a, A_SIGNAL_SLOT);
    node = AT(uint8_t *, a, A_NODE);
    if (!slot || !node) return;
    if (AT(int32_t, slot, SS_IDX_R) >= 0) {
        if (AT(int32_t, slot, SS_IDX_L) < 0) memcpy(slot + SS_HAND_L + MTX_T, slot + SS_HAND_R + MTX_T, 12);
        mode = 1;
    } else {
        __try {
            model = AT(uint8_t *, a, A_MODEL);
            sk = model ? AT(uint8_t *, model, M_SKELETON) : NULL;
            m = sk ? AT(const float *, sk, SK_WORLD) : NULL;
            n = sk ? AT(uint16_t, sk, SK_COUNT) : 0;
            if (m && n > 0 && n <= 512)
                for (i = 0; i < n; i++) {
                    const float *t = m + 12 * i + MTX_T / 4;
                    if (!_finite(t[0]) || !_finite(t[1]) || !_finite(t[2]) || fabsf(t[0]) > 1e6f || fabsf(t[1]) > 1e6f) continue;
                    if (!have || t[1] < p[1]) p[1] = t[1];
                    have = 1;
                }
        } __except (EXCEPTION_EXECUTE_HANDLER) { have = 0; }
        p[0] = AT(float, node, NODE_TRANS);
        p[2] = AT(float, node, NODE_TRANS + 8);
        if (!have || p[1] >= AT(float, node, NODE_TRANS + 4)) {   /* no usable joint: a player's height above the feet */
            p[1] = AT(float, node, NODE_TRANS + 4) - 24.0f * (float)AT(int32_t, a, A_SCALE_X + 4) / 4096.0f;
            mode = 3;
        } else mode = 2;
        memcpy(slot + SS_HAND_L + MTX_T, p, 12);
        memcpy(slot + SS_HAND_R + MTX_T, p, 12);
    }
    if (mode != b->itemAnchor) {
        b->itemAnchor = mode;
        mp_log("puppet: carried item %u drawn %s", b->itemWord & 0x7FF,
               mode == 1 ? "between the hand bones" : mode == 2 ? "above the top joint (no hand bones)" : "above the feet (no skeleton)");
    }
}

/* ---------------------------------------------------------------- interpolation */

static const PuppetState *ring_get(const Peer *p, uint32_t su)
{
    uint32_t i = su % RING;
    return (p->have[i] && p->ringU[i] == su) ? &p->ring[i] : NULL;
}

static int32_t lerp_i(int32_t a, int32_t b, float t) { return a + (int32_t)((float)(b - a) * t); }

/* Sample the stream at p->play: position/facing interpolated, discrete fields (clip, model,
 * flags) from the nearer state, clip time interpolated when both states play the same clip forward. */
static int sample(const Peer *p, PuppetState *out, float *animTime)
{
    uint32_t base = (uint32_t)floor(p->play), aU = 0, bU = 0, i;
    const PuppetState *a = NULL, *b = NULL;
    float t;
    for (i = 0; i < RING && !a; i++) { aU = base - i; a = ring_get(p, aU); }
    if (!a) return 0;
    for (i = 1; i <= 6 && !b && base + i <= p->newestU; i++) { bU = base + i; b = ring_get(p, bU); }
    *out = *a;
    *animTime = a->anim_time;
    if (!b) return 1;
    t = (float)((p->play - (double)aU) / (double)(bU - aU));
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    if (abs(b->x - a->x) > TELEPORT_Q12 || abs(b->y - a->y) > TELEPORT_Q12) {   /* warp: no sliding */
        if (t >= 0.5f) { *out = *b; *animTime = b->anim_time; }
        return 1;
    }
    if (t >= 0.5f) *out = *b;
    out->x = lerp_i(a->x, b->x, t);
    out->y = lerp_i(a->y, b->y, t);
    out->z = lerp_i(a->z, b->z, t);
    out->depth = lerp_i(a->depth, b->depth, t);
    out->facing = (uint16_t)(a->facing + (int16_t)((float)(int16_t)(b->facing - a->facing) * t));
    if (a->anim == b->anim && b->anim_time >= a->anim_time)
        *animTime = a->anim_time + (b->anim_time - a->anim_time) * t;
    else
        *animTime = (t >= 0.5f) ? b->anim_time : a->anim_time;
    return 1;
}

/* One sender tick per local tick, steered toward newest - the adaptive delay (60 Hz on both sides,
 * so this only absorbs jitter and clock drift). */
static void advance_clock(Peer *p)
{
    double target, err;
    if (p->ad.d <= 0) ad_reset(&p->ad, INTERP_DELAY);
    target = (double)p->newestU - p->ad.d;
    if (!p->playValid) { p->play = target; p->playValid = 1; return; }
    p->play += 1.0;
    err = target - p->play;
    if (err > 30.0 || err < -30.0) p->play = target;   /* resync after a stall */
    else p->play += err * 0.05;                        /* drift toward the target delay */
    ad_note(&p->ad, (double)p->newestU - p->play, DELAY_LO, DELAY_HI);
    if (p->play > (double)p->newestU) p->play = (double)p->newestU;   /* never extrapolate */
}


/* ---------------------------------------------------------------- minimap markers
 * One icon widget per remote player, a child of the minimap's own widget parent (work +72), so it is
 * drawn, scaled and destroyed with the minimap. Built the way MiniMap_BuildInitialIcons builds the party
 * icons (Sprite_SpawnFromItemId, then its blend/alpha/z fields; the z of the NPC icons, so a remote
 * marker is drawn under this player's own icon), with the player icon of the remote character (4062
 * Lest / 4063 Frey, as Player_SetCharacterVariantLestOrFrey picks for the own icon). Placed every tick
 * with Minimap_UpdateNpcIcons' transform; the scale is copied from this player's own icon (work +168),
 * so the expanded-view transition scales it too. Never freed by us: hidden when unused, forgotten when
 * the minimap task or its work changes (MiniMap_Render, the task's destroy, NULLs g_minimapTask). */
#define MM_W_ROOMS       56     /* -> 52-byte room records: +4/+8 origin, +28/+32 scale (Q12) */
#define MM_W_PARENT      72     /* parent task of the icon widgets */
#define MM_W_FLAGS       80     /* bit 0 built, 0x400 icons hidden (map menu mode) */
#define MM_W_PLAYER_ICON 168    /* widget of this player's icon (char 0) */
#define MM_W_LERP        920    /* u8 index into g_minimapLerpTable */
#define WG_SPRITE        8      /* widget -> sprite */
#define SP_FLAGS         8      /* bit 0 hidden, 0x40000000 linked into the draw list */
#define SP_PIVOT         96     /* float x, y */
#define SP_SCALE         804    /* float x, y */
#define SP_Z             812
#define SP_ALPHA         828
#define SP_DIRTY         880
#define SP_BLEND         964
#define MM_ICON_LEST     4062
#define MM_ICON_FREY     4063
#define MM_Z             (-55040)   /* the NPC icons' z (the own icon uses -55296: drawn on top) */
#define MM_ORDER         49367

typedef void *(__fastcall *SpawnIconFn)(void *parentTask, const uint32_t *args, int kind);
typedef void  (__fastcall *SetPosFn)(void *widget, int x, int y);
typedef void  (__fastcall *RetargetFn)(void *widget, uint32_t icon, int64_t a3, int64_t a4);
typedef void  (__fastcall *ResyncFn)(void *sprite);

static int      s_mmOk;                         /* signatures matched */
static uint8_t *s_mmTask, *s_mmWork;            /* the minimap the widgets belong to */
static struct { uint8_t *w; uint16_t icon; } s_mark[PUPPET_MAX_PEERS + 1];
static int      s_mmFails;

/* the player's HUD colour (hud.cpp: name tag and list) on the marker. A sprite's tint is the RGB floats
 * at +816/+820/+824 (Sprite_SetTintFromPacked555 +0x1B8BF0 and Sprite_SetColorTintFromU32_RGBA
 * +0x1B8C70 write them with +880 |= 0x8000), multiplied into the four corner colours by
 * Sprite_RefreshCornerColorsIfDirty (+0x1BB9D0) while the sprite is shown; +880 bit 0x100000 makes
 * that refresh use white instead. Puppet slot -> network player as mp.c's puppet_slot: on a guest its
 * own index is the host's (player 0). */
uint32_t hud_player_color(int player);   /* hud.cpp: ImU32, R in the low byte */
int      mp_player_index(void);          /* mp.c */
#define SP_TINT          816    /* float r, g, b */
static void sp_tint(uint8_t *sp, const float rgb[3])
{
    if (AT(float, sp, SP_TINT) == rgb[0] && AT(float, sp, SP_TINT + 4) == rgb[1] && AT(float, sp, SP_TINT + 8) == rgb[2]) return;
    memcpy(sp + SP_TINT, rgb, 12);
    AT(uint32_t, sp, SP_DIRTY) |= 0x8000u;
}

static void hud_rgb(int player, float rgb[3])
{
    uint32_t c = hud_player_color(player);
    rgb[0] = (float)(c & 0xFF) / 255.0f;
    rgb[1] = (float)((c >> 8) & 0xFF) / 255.0f;
    rgb[2] = (float)((c >> 16) & 0xFF) / 255.0f;
}

static void mm_tint(uint8_t *sp, int slot)
{
    static int logged;
    int me = mp_player_index(), player = (me > 0 && slot == me) ? 0 : slot;
    float rgb[3];
    hud_rgb(player, rgb);
    sp_tint(sp, rgb);
    if (!logged && (AT(uint32_t, sp, SP_DIRTY) & 0x100000u)) {
        logged = 1;
        mp_log("puppet: minimap marker sprite has +880 bit 0x100000 (drawn white): no player colour");
    }
}

/* This player's own icon (work +168: MiniMap_BuildInitialIcons builds it with the minimap, a Lest/Frey
 * switch retargets the same sprite) in this player's HUD colour too, only while a session runs (another
 * player synced): written every tick, so a rebuilt or retargeted icon gets it again. The game's tint is
 * kept from the first write and put back when the session ends; a rebuilt icon has the game's own. */
static uint8_t *s_ownSp;            /* the own icon's sprite we tinted (compared; written only while it is the live one) */
static float    s_ownWas[3];        /* its tint before */

static void mm_own_tint(uint8_t *pis)
{
    float rgb[3];
    if (s_ownSp && s_ownSp != pis) s_ownSp = NULL;     /* rebuilt or gone: the new sprite has the game's tint */
    if (!pis) return;
    if (mp_session_running()) {
        if (!s_ownSp) { s_ownSp = pis; memcpy(s_ownWas, pis + SP_TINT, 12); mp_log("puppet: own minimap icon in the player colour"); }
        hud_rgb(mp_player_index(), rgb);
        sp_tint(pis, rgb);
    } else if (s_ownSp) {                              /* the session ended: the game's tint again */
        sp_tint(pis, s_ownWas);
        s_ownSp = NULL;
        mp_log("puppet: own minimap icon back to the game's colour");
    }
}

static void mm_forget(void)
{
    memset(s_mark, 0, sizeof s_mark);
    s_mmTask = s_mmWork = NULL;
    s_ownSp = NULL;
}

static void mm_hide(uint8_t *w)
{
    uint8_t *sp = w ? AT(uint8_t *, w, WG_SPRITE) : NULL;
    if (sp) AT(uint32_t, sp, SP_FLAGS) |= 1;
}

/* the per-icon fields MiniMap_BuildInitialIcons writes after the spawn (scale comes per tick) */
static void mm_style(uint8_t *w)
{
    uint8_t *sp = AT(uint8_t *, w, WG_SPRITE);
    float a;
    if (!sp) return;
    AT(uint32_t, sp, SP_BLEND) = (AT(uint32_t, sp, SP_BLEND) & 0xFFFCFFFFu) | 0x1C0000u;
    a = (float)(AT(uint16_t, sp, SP_BLEND + 2) & 0x1F) / 31.0f;
    if (AT(float, sp, SP_ALPHA) != a) { AT(uint32_t, sp, SP_DIRTY) |= 0x8000u; AT(float, sp, SP_ALPHA) = a; }
    AT(int32_t, w, 64) = 1;
    AT(int32_t, sp, 192) = 1;
    AT(int32_t, w, 36) = MM_Z;
    AT(float, sp, SP_Z) = (float)MM_Z;
    AT(int32_t, w, 60) = MM_ORDER;
    AT(int32_t, sp, 4) = MM_ORDER;
    if (AT(uint32_t, sp, SP_FLAGS) & 0x40000000u) ((ResyncFn)RF4(PUP_RVA_Sprite_ResyncZOrder))(sp);
    AT(uint32_t, sp, SP_DIRTY) &= ~3u;
}

static uint8_t *mm_create(uint8_t *work, uint16_t icon)
{
    uint32_t args[10];
    uint8_t *parent = AT(uint8_t *, work, MM_W_PARENT), *w;
    if (!parent) return NULL;
    memset(args, 0, sizeof args);
    args[0] = icon;
    args[4] = 0x90;                     /* BuildInitialIcons' flags for the party icons */
    w = (uint8_t *)((SpawnIconFn)RF4(PUP_RVA_Sprite_SpawnFromItemId))(parent, args, 0);
    if (!w || !AT(uint8_t *, w, WG_SPRITE)) return NULL;
    mm_style(w);
    mp_log("puppet: minimap marker built (icon %u)", icon);
    return w;
}

static void mm_tick(void)
{
    uint8_t *task, *work, *me, *pi, *pis, *recs;
    uint16_t room;
    int i, hideAll;
    float L;
    if (!s_mmOk) return;
    task = RF4V(uint8_t *, PUP_RVA_g_minimapTask);
    if (!task) { mm_forget(); return; }                                   /* destroyed with its widgets */
    if (gsf() & (GSF_TITLE_OR_COOP | GSF_TITLE_MODE)) {                   /* the world is going down or the title runs: hide, then let go */
        if (task == s_mmTask) for (i = 1; i <= PUPPET_MAX_PEERS; i++) mm_hide(s_mark[i].w);
        mm_forget();
        return;
    }
    work = AT(uint8_t *, task, TASK_WORK);
    if (task != s_mmTask || work != s_mmWork) { mm_forget(); s_mmTask = task; s_mmWork = work; }
    if (!work || !(AT(uint32_t, work, MM_W_FLAGS) & 1)) return;
    me = (uint8_t *)party()[0];
    pi = AT(uint8_t *, work, MM_W_PLAYER_ICON);
    pis = pi ? AT(uint8_t *, pi, WG_SPRITE) : NULL;
    recs = AT(uint8_t *, work, MM_W_ROOMS);
    mm_own_tint(pis);
    room = me ? AT(uint16_t, me, A_ROOM) : 0xFFFF;
    hideAll = !me || !pis || !recs || !field_ok() || (AT(uint32_t, pis, SP_FLAGS) & 1)
           || (AT(uint32_t, work, MM_W_FLAGS) & 0x400) || (uint16_t)(room - 442) <= 11   /* maze floors: grid map */
           || own_scene();
    L = ((const float *)RF4(PUP_RVA_g_minimapLerpTable))[AT(uint8_t, work, MM_W_LERP)];
    for (i = 1; i <= PUPPET_MAX_PEERS; i++) {
        Peer *p = &s_peer[i];
        uint8_t *a = (uint8_t *)puppet_actor(i), *w, *sp, *rec;
        const PuppetState *nw = p->any ? &p->ring[p->newestU % RING] : NULL;
        uint16_t icon, proom;
        int32_t px, py, wx, wy;
        int ix, iy, door = 0;
        float pivot = 0.5f;
        if (hideAll || !nw || (s_tick - p->rxTick) >= STALE_TICKS || !(nw->flags & PST_IN_FIELD)) { mm_hide(s_mark[i].w); continue; }
        /* where the player is: its body here, else its newest state on another map. Shown the way
         * Minimap_UpdateNpcIcons shows a villager in another room: that room's record uses the same
         * minimap image (+0) as this room -> placed with that room's transform; that room's parent
         * image (+40, a building of this map) is this room's -> at the building's door spot (+44/+48,
         * pivot 0.25); otherwise not on this minimap */
        proom = a ? room : nw->map;
        if (a && p->hide) { mm_hide(s_mark[i].w); continue; }
        if (!a && (proom >= 872 || (uint16_t)(proom - 442) <= 11)) { mm_hide(s_mark[i].w); continue; }
        if (!a && proom != room) {
            const uint8_t *mine = recs + 52u * room, *theirs = recs + 52u * proom;
            if (AT(int32_t, theirs, 0) == AT(int32_t, mine, 0)) door = 0;
            else if (AT(int32_t, theirs, 40) == AT(int32_t, mine, 0)) door = 1;
            else { mm_hide(s_mark[i].w); continue; }
        }
        wx = a ? AT(int32_t, a, A_X) : nw->x;
        wy = a ? AT(int32_t, a, A_Y) : nw->y;
        /* the character the other player chose (charmodel.c, DESIGN section 9): its face_s icon, as this PC's own icon shows it;
         * no costume, or one without a face: Lest/Frey */
        icon = (uint16_t)charmodel_map_icon_of_model(nw->model_base);
        if (!icon) icon = (nw->flags & PST_LEST) ? MM_ICON_LEST : MM_ICON_FREY;
        if (!s_mark[i].w) {
            if (s_mmFails > 3) continue;
            s_mark[i].w = mm_create(work, icon);
            s_mark[i].icon = icon;
            if (!s_mark[i].w) { s_mmFails++; continue; }
        } else if (s_mark[i].icon != icon) {
            ((RetargetFn)RF4(PUP_RVA_Sprite_RetargetToItemId))(s_mark[i].w, icon, 0, 0);
            mm_style(s_mark[i].w);
            s_mark[i].icon = icon;
        }
        w = s_mark[i].w;
        sp = AT(uint8_t *, w, WG_SPRITE);
        if (!sp) continue;
        /* Minimap_UpdateNpcIcons: record of the player's room, x/y >> 12 (door: the record's spot) */
        rec = recs + 52u * proom;
        if (door) {
            px = AT(int32_t, rec, 44) + 2 * (i - 1);   /* a few units apart, as the game stacks villagers */
            py = AT(int32_t, rec, 48);
            pivot = 0.25f;
        } else {
            px = AT(int32_t, rec, 4) + (int32_t)(((int64_t)AT(int32_t, rec, 28) * ((int64_t)wx >> 12)) >> 12);
            py = AT(int32_t, rec, 8) + (int32_t)(((int64_t)AT(int32_t, rec, 32) * ((int64_t)wy >> 12)) >> 12);
        }
        ix = (int)((float)px * L + (float)px * L);
        iy = (int)((float)py * L + (float)py * L);
        ((SetPosFn)RF4(PUP_RVA_UI_SetWidgetPosition))(w, (int)((float)ix - (L * 12.0f + 634.0f)),
                                                      (int)(((1.0f - L) * 432.0f - (L * 64.0f + 78.0f)) + (float)iy));
        AT(float, sp, SP_PIVOT) = pivot;
        AT(float, sp, SP_PIVOT + 4) = pivot;
        AT(float, sp, SP_SCALE) = AT(float, pis, SP_SCALE);
        AT(float, sp, SP_SCALE + 4) = AT(float, pis, SP_SCALE + 4);
        mm_tint(sp, i);
        AT(uint32_t, sp, SP_FLAGS) &= ~1u;
    }
}

/* ---------------------------------------------------------------- dizzy chicks (stunfx, DESIGN.md section 7 "Dizzy")
 * The game's dizzy state: a hit whose stun value (attack +334) fills the target's stats +168 meter past 100
 * sets actor +0xB4 bit 0x100 (Combat_GetStatusProcMask +0x961B0); the hurt tick (Actor_TickDamageHurtStunDecay
 * +0xA70D0) or the knockdown tick (Actor_TickKnockdownRecover +0xA7BF0) then calls the dizzy begin (+0xA9DF0,
 * misnamed Actor_BeginFallIntoPitDeath in the IDB): state +0x1CC = 6 with clip anim base + 5, timer +578 =
 * 240, task tick = the dizzy tick (+0xA9F60, misnamed Actor_TickFallingDeathAnim: counts the timer down, 2
 * more per frame while the player mashes, then the actor's +0x48 callback), Sfx_PlayAtWorldPos(SE_PIYORI
 * 0x1002251) and Action_TriggerAttacker(actor task, 24, {x, y, depth}) twice, the second with payload +88 =
 * 0x8000: ActionConstructor_OrbitAroundParentVFX (+0xBF9E0, slot 24 of g_actionConstructorTable +0x4C74E0)
 * makes the yellow chick sprite (archive 2220, piyo) and installs ActionTask_TickOrbitAroundParent (+0xBFAB0),
 * which circles the parent (the action task's parent task's actor) while that actor's task tick is the dizzy
 * tick (the compare at +0xBFB54), then fades the chick by 4 alpha per frame and ends it
 * (ActionTask_TickPausedNoInputContext +0xB6C50).
 * All of it runs on the dizzy actor's own PC only. The clip reaches the other PCs in the stream, the chicks
 * did not: a puppet's tick is never the dizzy tick. Now the sender streams the dizzy tick as a flag
 * (PST_DIZZY, companions.c CSF_DIZZY) and the receiver fires the same action twice on the puppet's task when
 * it comes on (and the sound when the flag itself came on), and gives each chick dz_star_tick: the game's
 * orbit tick, with the parent's task tick set to the dizzy tick for the call while the sender is still
 * dizzy and the puppet shown (stunfx_logic.h). When it ends, or the puppet hides, the orbit tick sees the
 * puppet's own tick and the chick fades and ends as the game's do; the chicks are children of the puppet's
 * task and die with it (despawn, another room, the player left). */
#define PUP_RVA_Actor_TickDizzy                  0xA9F60   /* IDB: Actor_TickFallingDeathAnim (compared, swapped in for the orbit call) */
#define PUP_RVA_Action_TriggerAttacker           0xB55B0   /* (parent task, action id, payload[112]) -> action Task_t* or NULL */
#define PUP_RVA_ActionConstructor_Orbit          0xBF9E0   /* ActionConstructor_OrbitAroundParentVFX: slot 24 */
#define PUP_RVA_ActionTask_TickOrbitAroundParent 0xBFAB0   /* (action work) */
#define PUP_RVA_g_actionConstructorTable         0x4C74E0  /* fn*[]; entry 24 = the orbit constructor */
#define PUP_RVA_Sfx_PlayAtWorldPos               0xA4770   /* (id, x_q12, y_q12, volume) */
#define ACT_DIZZY_CHICK      24
#define SFX_PIYORI           0x1002251u   /* SE_PIYORI, what the dizzy begin plays at the actor */
#define DZ_PAYLOAD_ANGLE     88           /* payload u16: the chick's start angle (ActionConstructor_OrbitAroundParentVFX -> work +168) */
#define AW_TASK              0x40         /* action work +64: its Task_t */
#define TASK_PARENT          0x58         /* Task_t: parent task */
#define DZ_LOG_MAX           12

static const struct { uint32_t rva; uint8_t n; uint8_t b[16]; const char *name; } s_dzSig[] = {
    { PUP_RVA_Actor_TickDizzy,                  16, {0x40,0x53,0x48,0x83,0xEC,0x20,0x8B,0x91,0x58,0x01,0x00,0x00,0x48,0x8B,0xD9,0xE8}, "the dizzy tick (Actor_TickFallingDeathAnim)" },
    { PUP_RVA_Action_TriggerAttacker,           16, {0x48,0x89,0x6C,0x24,0x10,0x48,0x89,0x74,0x24,0x20,0x57,0x48,0x83,0xEC,0x20,0xF6}, "Action_TriggerAttacker" },
    { PUP_RVA_ActionConstructor_Orbit,          16, {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x74,0x24,0x10,0x57,0x48,0x83,0xEC,0x20,0x83}, "ActionConstructor_OrbitAroundParentVFX" },
    { PUP_RVA_ActionTask_TickOrbitAroundParent, 16, {0x40,0x53,0x48,0x8B,0x41,0x40,0x48,0x8D,0x1D,0x93,0x5E,0x41,0x00,0x4C,0x8B,0xD1}, "ActionTask_TickOrbitAroundParent" },
    /* mov rax, [r11] (the parent actor's task); lea rcx, dizzy tick; cmp [rax+38h], rcx; jz */
    { PUP_RVA_ActionTask_TickOrbitAroundParent + 0xA4, 15, {0x49,0x8B,0x03,0x48,0x8D,0x0D,0x02,0xA4,0xFE,0xFF,0x48,0x39,0x48,0x38,0x74}, "ActionTask_TickOrbitAroundParent (dizzy tick compare)" },
    { PUP_RVA_Sfx_PlayAtWorldPos,               10, {0x48,0x89,0x5C,0x24,0x10,0x48,0x89,0x6C,0x24,0x18}, "Sfx_PlayAtWorldPos" },
};
static int     s_dzOk;       /* s_dzSig matched and slot 24 is the orbit constructor */
static int     s_dzFault;    /* a fault in the chick code: off for this session */
static int     s_dzLogs;
static DzTable s_dz;

typedef void *(__fastcall *TriggerFn)(void *parentTask, uint32_t id, void *payload);
typedef void  (__fastcall *SfxFn)(uint32_t id, int32_t x, int32_t y, float vol);

static void dz_install(void)
{
    int i;
    s_dzOk = 0;
    s_dzFault = 0;
    memset(&s_dz, 0, sizeof s_dz);
    for (i = 0; i < (int)(sizeof s_dzSig / sizeof s_dzSig[0]); i++)
        if (memcmp(RF4(s_dzSig[i].rva), s_dzSig[i].b, s_dzSig[i].n)) {
            mp_log("puppet: %s at +%X has unexpected bytes; no dizzy chicks", s_dzSig[i].name, s_dzSig[i].rva);
            return;
        }
    if (((void **)RF4(PUP_RVA_g_actionConstructorTable))[ACT_DIZZY_CHICK] != RF4(PUP_RVA_ActionConstructor_Orbit)) {
        mp_log("puppet: action %d is not the orbit constructor; no dizzy chicks", ACT_DIZZY_CHICK);
        return;
    }
    s_dzOk = 1;
}

int puppet_actor_dizzy(void *actor)
{
    uint8_t *t;
    if (!s_dzOk || !actor || !(t = AT(uint8_t *, actor, A_TASK))) return 0;
    return AT(void *, t, P_TASK_TICK) == RF4(PUP_RVA_Actor_TickDizzy);
}

/* a chick's tick: the game's orbit tick, which keeps the chick circling only while its parent's task tick is
 * the dizzy tick; for the call that tick is the dizzy tick while the stream says so (dz_keep), and the
 * parent's own tick otherwise (the chick fades and ends) */
static void __fastcall dz_star_tick(void *work)
{
    uint8_t *w = (uint8_t *)work, *t = AT(uint8_t *, w, AW_TASK), *par = t ? AT(uint8_t *, t, TASK_PARENT) : NULL;
    uint8_t *a = par ? AT(uint8_t *, par, TASK_WORK) : NULL, *at = a ? AT(uint8_t *, a, A_TASK) : NULL;
    int keep = !s_dzFault && at == par && at && dz_keep(&s_dz, w, a, s_tick);
    void *saved = keep ? AT(void *, at, P_TASK_TICK) : NULL;
    __try {
        if (keep) AT(void *, at, P_TASK_TICK) = RF4(PUP_RVA_Actor_TickDizzy);
        ((ActorFn)RF4(PUP_RVA_ActionTask_TickOrbitAroundParent))(work);
        if (keep) AT(void *, at, P_TASK_TICK) = saved;
    } __except (mp_fault_filter(GetExceptionInformation(), "puppet", "the dizzy chicks", "off for this session")) {
        if (keep) AT(void *, at, P_TASK_TICK) = saved;
        s_dzFault = 1;
        if (t) AT(uint32_t, t, P_TASK_FLAGS) |= 0x100;   /* end this chick */
    }
    if (!t || AT(void *, t, P_TASK_TICK) != (void *)dz_star_tick) dz_drop_star(&s_dz, w);   /* it moved on to its end */
}

/* the dizzy begin's two Action_TriggerAttacker calls (+0xA9F02 / +0xA9F1E), on the shown actor's task */
static void dz_spawn(uint8_t *a, uint8_t gen, int sound)
{
    uint8_t payload[112], *task = AT(uint8_t *, a, A_TASK);
    int k, n = 0;
    if (!task) return;
    for (k = 0; k < 2; k++) {
        uint8_t *t, *w;
        memset(payload, 0, sizeof payload);
        AT(int32_t, payload, 0) = AT(int32_t, a, A_X);
        AT(int32_t, payload, 4) = AT(int32_t, a, A_Y);
        AT(int32_t, payload, 8) = AT(int32_t, a, A_DEPTH);
        AT(uint16_t, payload, DZ_PAYLOAD_ANGLE) = k ? 0x8000 : 0;
        t = (uint8_t *)((TriggerFn)RF4(PUP_RVA_Action_TriggerAttacker))(task, ACT_DIZZY_CHICK, payload);
        if (!t || !(w = AT(uint8_t *, t, TASK_WORK))) continue;
        /* not the orbit tick (it ended in its constructor) or no room to track it: left to the game (it fades) */
        if (AT(void *, t, P_TASK_TICK) == RF4(PUP_RVA_ActionTask_TickOrbitAroundParent) && dz_add_star(&s_dz, w, a, gen)) {
            AT(void *, t, P_TASK_TICK) = (void *)dz_star_tick;
            n++;
        }
    }
    if (sound) ((SfxFn)RF4(PUP_RVA_Sfx_PlayAtWorldPos))(SFX_PIYORI, AT(int32_t, a, A_X), AT(int32_t, a, A_Y), 1.0f);
    if (s_dzLogs < DZ_LOG_MAX) { s_dzLogs++; mp_log("puppet: dizzy chicks over actor %p (char %u): %d of 2 circling%s", (void *)a, AT(uint32_t, a, 0x08), n, sound ? ", sound" : ""); }
}

void puppet_dizzy_show(void *actor, int flag, int shown)
{
    uint8_t gen = 0;
    int r;
    if (!s_ok || !s_dzOk || s_dzFault || !actor) return;
    __try {
        r = dz_set(&s_dz, actor, flag, shown, s_tick, &gen);
        if (r & DZ_SPAWN) dz_spawn((uint8_t *)actor, gen, (r & DZ_SOUND) != 0);
    } __except (mp_fault_filter(GetExceptionInformation(), "puppet", "the dizzy chicks", "off for this session")) { s_dzFault = 1; }
}

void puppet_dizzy_forget(void *actor)
{
    if (actor) dz_forget(&s_dz, actor);
}

/* ---------------------------------------------------------------- API */

int puppet_install(void)
{
    int i;
    s_ok = 0;
    for (i = 0; i < (int)(sizeof s_sig / sizeof s_sig[0]); i++) {
        if (memcmp(RF4(s_sig[i].rva), s_sig[i].b, s_sig[i].n)) {
            mp_log("puppet: %s at +%X has unexpected bytes; puppets disabled", s_sig[i].name, s_sig[i].rva);
            return 0;
        }
    }
    for (i = 0; i <= PUPPET_MAX_PEERS; i++) { memset(&s_peer[i], 0, sizeof s_peer[i]); s_peer[i].body = -1; }
    memset(s_body, 0, sizeof s_body);
    s_shOk = 1;
    for (i = 0; i < (int)(sizeof s_shSig / sizeof s_shSig[0]); i++)
        if (memcmp(RF4(s_shSig[i].rva), s_shSig[i].b, s_shSig[i].n)) {
            mp_log("puppet: %s at +%X has unexpected bytes; shadows not de-duplicated", s_shSig[i].name, s_shSig[i].rva);
            s_shOk = 0;
            break;
        }
    s_mmOk = 1;
    for (i = 0; i < (int)(sizeof s_mmSig / sizeof s_mmSig[0]); i++)
        if (memcmp(RF4(s_mmSig[i].rva), s_mmSig[i].b, s_mmSig[i].n)) {
            mp_log("puppet: %s at +%X has unexpected bytes; no minimap markers", s_mmSig[i].name, s_mmSig[i].rva);
            s_mmOk = 0;
            break;
        }
    s_busyOk = !memcmp(RF4(PUP_RVA_Npc_IsBusyOrInaccessible), s_busySig, sizeof s_busySig);
    if (!s_busyOk) mp_log("puppet: Npc_IsBusyOrInaccessible at +%X has unexpected bytes; stunned state not sent", PUP_RVA_Npc_IsBusyOrInaccessible);
    dz_install();   /* stunfx: the dizzy chicks (a mismatch only leaves them off) */
    mm_forget();
    s_ok = 1;
    mp_log("puppet: installed (state %u bytes)", (unsigned)sizeof(PuppetState));
    return 1;
}

/* ---------------------------------------------------------------- the local player's hold pose
 * While this player holds another player (a glove grab, pvp_grab.inc) it shows the game's carry clips
 * without entering the game's hold: Player_AttachHeldItem (+0x172170) needs a real held actor at +0x108
 * and its throw runs Item_ApplyThrowVelocity on it. The game picks every carry clip only from stats +178
 * != 0 (the held item id), at state changes:
 *   lift      anim base + 17, state 18 (Player_AttachHeldItem, not looped; Player_TickHoldingItem ends it)
 *   hold idle anim base + 13, state 14 (Player_AnimEndTransition +0x16F8C0)
 *   carry walk / run  anim base + 14 / + 15, states 15 / 16 (Player_TickWalking +0x170770, the same
 *             choice as walk 3 / run 4)
 *   throw     anim base + 19, state 20 (Player_TickThrowAction_BranchOnHeldFlagsAndScene +0x172890)
 * Here only the clip is swapped (+0x1D0 and the model's bound clip, as the game's own changes do); the
 * action state +0x1CC stays the game's: Player_TickMovementStep (+0x171010) sends state 15/16 without
 * stats +178 straight back to Player_AnimEndTransition every frame, and Player_TickIdle (+0x1701A0) does
 * the same for 14. The game changes the clip only at a state change (always through
 * Actor_ClearCurrentAnimAndReset +0x9FA10, which releases +0x1D0, so the refcounts stay right); the
 * next step then swaps again. Runs from puppet_capture (before the tick chain), so the stream always
 * carries the carry clip; on this PC the frame of a state change shows the game's clip once. Only the
 * idle (1, 2 stretch, 26/27 low HP), walk (3) and run (4) states are covered: an attack, a hurt or a
 * roll shows the game's clip, and the carry clip comes back when the game is back in one of them. */
#define HP_LIFT   17
#define HP_IDLE   13
#define HP_WALK   14
#define HP_RUN    15
#define HP_THROW  19
#define A_CARRIER 0x110   /* the actor carrying this one (Actor_OnGrabbedByMount) */
#define SF_NO_CLIPS 0x40  /* actor +0x10: the game binds no clips (Actor_ClearCurrentAnimAndReset) */
#define PUP_RVA_Actor_TickWhileCarriedByMount 0xAA1C0

enum { HPP_NONE, HPP_LIFTING, HPP_HOLDING, HPP_THROWING };
static int      s_hpMode;        /* PUPPET_HOLD_* (pvp_grab.inc) */
static int      s_hpPhase;
static uint8_t *s_hpActor;       /* the body the phase belongs to */
static uint32_t s_hpClip;        /* the clip we bound and still bound (0 = the game's clip is on) */
static uint32_t s_hpGameClip;    /* the game's clip it replaced, put back at the end */
static int      s_hpGameLoop;
static int      s_hpState;       /* +0x1CC when it was bound */

void puppet_set_hold_pose(int mode)
{
    if (mode == PUPPET_HOLD_THROW && s_hpMode == PUPPET_HOLD_OFF) return;   /* nothing held: nothing to throw */
    if (mode != s_hpMode) mp_log("puppet: hold pose %s", mode == PUPPET_HOLD_ON ? "on" : mode == PUPPET_HOLD_THROW ? "throw" : "off");
    if (mode != s_hpMode) s_hpPhase = HPP_NONE;
    s_hpMode = mode;
}

static int hold_clip_for(int st)
{
    switch (st) {
    case 1: case 2: case 26: case 27: return HP_IDLE;
    case 3: return HP_WALK;
    case 4: return HP_RUN;
    }
    return -1;
}

static int bind_own_clip(uint8_t *a, uint32_t id, int loop)
{
    uint8_t *model = AT(uint8_t *, a, A_MODEL);
    uint32_t cur = AT(uint32_t, a, A_ANIM_ID);
    void *arc;
    if (!model || !id || id >= 0x8000 || !charmodel_is_clip_file(id)) return 0;
    arc = ((LoadFn)RF4(PUP_RVA_nsFileArchive_Load))((int)id, 0x40, 0, 0);
    if (!arc) return 0;
    AT(uint32_t, a, A_ANIM_ID) = id;
    ((ApplyAnimFn)RF4(PUP_RVA_Actor_ApplyAnimArchiveToWidget))(model, arc);   /* time 0, clears "ended" */
    if (cur) ((ReleaseFn)RF4(PUP_RVA_nsFileArchive_Release))((int)cur, 0);
    if (loop) AT(uint32_t, model, N_FLAGS) |= M_FLAG_LOOP;
    else AT(uint32_t, model, N_FLAGS) &= ~M_FLAG_LOOP;
    return 1;
}

/* put the game's clip back if ours is still on */
static void hold_restore(uint8_t *a)
{
    if (s_hpClip && AT(uint32_t, a, A_ANIM_ID) == s_hpClip && s_hpGameClip) bind_own_clip(a, s_hpGameClip, s_hpGameLoop);
    s_hpClip = 0;
}

static void hold_pose_step(uint8_t *a)
{
    uint8_t *model, *task;
    uint32_t cur, want;
    int st, rel, loop = 1, ended;
    uint16_t base;
    if (a != s_hpActor) { s_hpActor = a; s_hpClip = 0; s_hpPhase = HPP_NONE; }   /* a new body: the old one took our clip */
    if (!a || !(model = AT(uint8_t *, a, A_MODEL)) || model != AT(uint8_t *, a, A_NODE)) return;
    cur = AT(uint32_t, a, A_ANIM_ID);
    st = AT(int32_t, a, A_ACTION_STATE);
    ended = (AT(uint32_t, model, N_FLAGS) & 8) != 0;
    if (s_hpClip && cur != s_hpClip) s_hpClip = 0;   /* the game bound its own clip (a state change) and released ours */
    if (s_hpMode == PUPPET_HOLD_OFF) { hold_restore(a); s_hpPhase = HPP_NONE; return; }
    base = AT(uint16_t, a, A_ANIM_BASE);
    task = AT(uint8_t *, a, A_TASK);
    if (!base || (AT(uint32_t, a, A_STATUS_FLAGS) & (SF_NO_CLIPS | SF_RIDING)) || AT(void *, a, A_CARRIER)
        || (AT(uint32_t, a, A_CONTROL_FLAGS) & CF_DYING) || RF4V(void *, PUP_RVA_g_currentScene) || !task) {
        hold_restore(a);   /* riding, carried, a scene: the game's clip */
        if (s_hpMode == PUPPET_HOLD_THROW) s_hpMode = PUPPET_HOLD_OFF;
        s_hpPhase = HPP_NONE;
        return;
    }
    rel = hold_clip_for(st);
    if (s_hpMode == PUPPET_HOLD_THROW) {
        if (s_hpPhase == HPP_THROWING) {
            if (s_hpClip == (uint32_t)(base + HP_THROW) && !ended && st == s_hpState) return;   /* still throwing */
            hold_restore(a);
            s_hpMode = PUPPET_HOLD_OFF; s_hpPhase = HPP_NONE;
            return;
        }
        if (rel < 0) { hold_restore(a); s_hpMode = PUPPET_HOLD_OFF; s_hpPhase = HPP_NONE; return; }
        rel = HP_THROW; loop = 0; s_hpPhase = HPP_THROWING;
    } else {
        if (s_hpPhase == HPP_LIFTING) {
            if (s_hpClip == (uint32_t)(base + HP_LIFT) && !ended && st == s_hpState) return;   /* still lifting */
            s_hpPhase = HPP_HOLDING;
        }
        if (s_hpPhase == HPP_NONE) {   /* the lift first, only from standing */
            s_hpPhase = HPP_HOLDING;
            if (rel == HP_IDLE) { rel = HP_LIFT; loop = 0; s_hpPhase = HPP_LIFTING; }
        }
        if (rel < 0) { hold_restore(a); return; }   /* a state the pose does not cover: the game's clip */
    }
    want = base + (uint32_t)rel;
    if (s_hpClip == want && cur == want) return;
    if (!s_hpClip) { s_hpGameClip = cur; s_hpGameLoop = (AT(uint32_t, model, N_FLAGS) & M_FLAG_LOOP) != 0; }
    if (bind_own_clip(a, want, loop)) { s_hpClip = want; s_hpState = st; }
    else if (s_hpPhase == HPP_THROWING) { s_hpMode = PUPPET_HOLD_OFF; s_hpPhase = HPP_NONE; }
}

/* a bird map object: its draw callback (actor +0x48), set by Critter_InitBirdOrDespawn (+0x1474A0) */
#define PUP_RVA_Bird_DrawCallback 0x147BA0
/* PuppetState.lifted 0xFFF0 + colour: a bird (map objects share char 1001: the char says nothing). Its colour is
 * its sprite, actor +472 = archive 1262 + 0..3 (OBJ_BIRD_BLUE / BROWN / GREEN / PINK), rolled at its init. */
#define LIFTED_BIRD0  0xFFF0
#define BIRD_SPRITE0  1262
#define A_SPRITE_ID   472
#define PUP_RVA_Resource_AttachToTask 0x9F100   /* (actor, archive, 2 = sprite): detaches the old one first */
static int is_bird(const uint8_t *a) { return a && AT(void *, a, 0x48) == RF4(PUP_RVA_Bird_DrawCallback); }
static int lifted_is_bird(uint16_t l) { return l >= LIFTED_BIRD0 && l <= LIFTED_BIRD0 + 3; }
static int bird_colour(const uint8_t *a)
{
    int c = (int)AT(uint32_t, a, A_SPRITE_ID) - BIRD_SPRITE0;
    return c >= 0 && c <= 3 ? c : 0;
}
/* the stand-in shows the carried bird's colour: the sprite as Critter_InitBirdOrDespawn binds it, its scale again */
static void bird_paint(uint8_t *a, int colour)
{
    uint8_t *spr;
    if ((int)AT(uint32_t, a, A_SPRITE_ID) == BIRD_SPRITE0 + colour) return;
    ((void (__fastcall *)(void *, int, int))RF4(PUP_RVA_Resource_AttachToTask))(a, BIRD_SPRITE0 + colour, 2);
    if ((spr = AT(uint8_t *, a, 40)) != NULL) { AT(uint32_t, spr, 804) = 1051372203u; AT(uint32_t, spr, 808) = 1051372203u; }   /* 1/3, as the init */
}

/* ---------------------------------------------------------------- lifted actors
 * PuppetState.lifted names the char of a non-item actor the sender carries. Here that actor is a
 * monster mirror (monsters.c: only the room's authority can grab a monster, a mirror's tick is empty so
 * Npc_IsBusyOrInaccessible never lets this PC grab it) or a companion puppet (companions.c), both
 * children of g_gameMainTask placed from their own streams in monsters_tick / companions_tick, which run
 * before this. The nearest actor of that char within LIFT_RANGE of the sender's puppet (not a player) gets
 * the puppet's x/y/depth and a height above its head (the puppet's +0xAC height + 4 units, the top of a
 * lifted pose), then its own post-tick draws it there. Visual only: nothing is sent, nothing else changes. */
#define LIFT_RANGE   (40 << 12)
#define LIFT_ABOVE   4
/* Birds (map objects, OBJ_BIRD_*) are each PC's own: every PC spawns them from the map's records with its own
 * random roll (Critter_InitBirdOrDespawn +0x1474A0), so the bird another player carries has no twin here and
 * nothing was shown (2026-10-30). Here the nearest free bird of this map stands in, at any distance; with none,
 * one is made from the map's own bird record (MOBJ type 27) with its spawn chance (record dword 8) set to 0,
 * which skips the roll, through Map_SpawnEntityByCategoryAndIdx (+0x13FAB0, category 1001, what
 * Map_SpawnAllEntities does for each record). */
#define BIRD_MOBJ_TYPE      27
#define BIRD_SPAWN_GAP      120      /* frames between stand-in spawns */
#define MAPWORK_MOBJ_N      652      /* i16 MOBJ records (world.c) */
#define MAPWORK_MOBJ_P      280      /* int32_t *[]: 64-byte records */
#define PUP_RVA_Map_SpawnEntityByCategoryAndIdx 0x13FAB0
static uint32_t s_birdSpawnAt;
static void bird_spawn_standin(void)
{
    uint8_t *mt = RF4V(uint8_t *, PUP_RVA_g_currentMapTask), *mw = mt ? AT(uint8_t *, mt, TASK_WORK) : NULL;
    int i, n;
    if (!mw || (s_birdSpawnAt && s_tick - s_birdSpawnAt < BIRD_SPAWN_GAP)) return;
    s_birdSpawnAt = s_tick | 1;
    n = AT(int16_t, mw, MAPWORK_MOBJ_N);
    for (i = 0; i < n; i++) {
        int32_t *r = AT(int32_t *, mw, MAPWORK_MOBJ_P + 8 * i), cfg[16];
        if (!r || (uint16_t)r[0] != BIRD_MOBJ_TYPE) continue;
        memcpy(cfg, r, sizeof cfg);
        cfg[8] = 0;   /* no despawn roll */
        ((void (__fastcall *)(void *, uint32_t, uint16_t *))RF4(PUP_RVA_Map_SpawnEntityByCategoryAndIdx))(mw, 1001, (uint16_t *)cfg);
        mp_log("puppet: a bird stands in for the one another player carries (this map's bird record %d)", i);
        return;
    }
    mp_log("puppet: another player carries a bird, and this map has no bird record to show one");
}

static void lift_one(uint8_t *pp, uint16_t chr)
{
    uint8_t *root = RF4V(uint8_t *, PUP_RVA_g_gameMainTask), *first, *t, *best = NULL;
    int64_t bd = 0;
    int guard = 0, bird = lifted_is_bird(chr);
    if (!root || !(first = AT(uint8_t *, root, 0x60))) return;   /* TASK_FIRST_CHILD */
    t = first;
    do {
        uint8_t *a = AT(uint8_t *, t, TASK_WORK);
        /* an actor's work +0 is its task; not every child is an actor (g_char, +0xAD050) */
        if (a && a != pp && AT(uint8_t *, a, 0) == t && (bird ? is_bird(a) : AT(uint32_t, a, 0x08) == chr)
            && !(AT(uint32_t, a, A_STATUS_FLAGS) & (1 | SF_ITEM)) && !(AT(uint32_t, t, P_TASK_FLAGS) & 0x100)
            && !(bird && AT(void *, t, P_TASK_TICK) == RF4(PUP_RVA_Actor_TickHeldItem))) {   /* not one carried here */
            int64_t dx = (int64_t)AT(int32_t, a, A_X) - AT(int32_t, pp, A_X), dy = (int64_t)AT(int32_t, a, A_Y) - AT(int32_t, pp, A_Y);
            if ((bird || (dx >= -LIFT_RANGE && dx <= LIFT_RANGE && dy >= -LIFT_RANGE && dy <= LIFT_RANGE)) && (!best || dx * dx + dy * dy < bd)) {
                best = a; bd = dx * dx + dy * dy;
            }
        }
        t = AT(uint8_t *, t, 0x70);   /* TASK_CHILD_NEXT */
    } while (t && t != first && ++guard < 8192);
    if (!best) { if (bird) bird_spawn_standin(); return; }
    if (bird) bird_paint(best, chr - LIFTED_BIRD0);
    AT(int32_t, best, A_X) = AT(int32_t, pp, A_X);
    AT(int32_t, best, A_Y) = AT(int32_t, pp, A_Y);
    AT(int32_t, best, A_DEPTH) = AT(int32_t, pp, A_DEPTH);
    AT(int32_t, best, A_Z) = -((int32_t)(AT(uint16_t, pp, A_HEIGHT) + LIFT_ABOVE) << 12);
}

void puppet_lift_tick(void)
{
    int i;
    static int faulted;
    if (!s_ok || faulted) return;
    __try {
        for (i = 1; i <= PUPPET_MAX_PEERS; i++) {
            Peer *p = &s_peer[i];
            if (p->body < 0 || !p->lifted || p->hide || !s_body[p->body].actor || s_body[p->body].dying) continue;
            lift_one(s_body[p->body].actor, p->lifted);
        }
    } __except (mp_fault_filter(GetExceptionInformation(), "puppet", "actors other players carry", "off for this session")) { faulted = 1; }
}

int puppet_capture(PuppetState *o)
{
    uint8_t *a = (uint8_t *)party()[0], *model, *node, *stats;
    int32_t tx, ty;
    memset(o, 0, sizeof *o);
    o->version = PUPPET_STATE_VER;
    o->seq = ++s_capSeq;
    if (!a || !world_ok()) return 0;
    __try { hold_pose_step(a); }
    __except (mp_fault_filter(GetExceptionInformation(), "puppet", "the hold pose", "off for this session")) { s_hpMode = PUPPET_HOLD_OFF; s_hpClip = 0; }
    o->map = room_id();
    if (field_ok()) o->flags |= PST_IN_FIELD;
    /* scenecast: any scene but a plain talk (VM-only story scenes too); bedwait: not a bed waiting for the others */
    if (sleep_scene_hides_others(RF4V(void *, PUP_RVA_g_currentScene) || mp_local_scene(0), sleep_bed_waiting())) o->flags |= PST_BUSY;
    if (AT(uint32_t, a, A_CONTROL_FLAGS) & CF_LEST) o->flags |= PST_LEST;
    node = AT(uint8_t *, a, A_NODE);
    model = AT(uint8_t *, a, A_MODEL);
    if (node && (AT(uint32_t, node, N_FLAGS) & 1)) o->flags |= PST_HIDDEN;
    if (model) {
        float r = AT(float, model, M_RATE) * 256.0f;
        if (AT(uint32_t, model, N_FLAGS) & M_FLAG_LOOP) o->flags |= PST_ANIM_LOOP;
        o->anim_time = AT(float, model, M_TIME);
        o->anim_rate_q8 = (int16_t)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
    }
    tx = AT(int32_t, a, A_TILE_X); ty = AT(int32_t, a, A_TILE_Y);
    o->tile_x = (int8_t)(tx > 127 ? 127 : tx < -128 ? -128 : tx);
    o->tile_y = (int8_t)(ty > 127 ? 127 : ty < -128 ? -128 : ty);
    o->x = AT(int32_t, a, A_X);
    o->y = AT(int32_t, a, A_Y);
    o->z = AT(int32_t, a, A_Z);
    o->depth = AT(int32_t, a, A_DEPTH);
    o->facing = AT(uint16_t, a, A_FACING);
    o->model_yaw = AT(uint16_t, a, A_MODEL_YAW);
    o->anim = (uint16_t)AT(uint32_t, a, A_ANIM_ID);
    o->action_state = (uint16_t)AT(int32_t, a, A_ACTION_STATE);
    {
        static uint16_t lastAnim;
        if (o->anim != lastAnim && is_throw_clip(o->anim, AT(uint16_t, a, A_ANIM_BASE)) && s_throwLogs < THROW_LOG_MAX) {
            s_throwLogs++;
            mp_log("puppet: my throw (state %u, clip %u) goes out in the stream", o->action_state, o->anim);
        }
        lastAnim = o->anim;
    }
    o->model_res = (uint16_t)AT(uint32_t, a, A_MODEL_RES);
    o->model_base = AT(uint16_t, a, A_MODEL_BASE);
    o->anim_base = AT(uint16_t, a, A_ANIM_BASE);
    o->outfit_base = (uint16_t)AT(int32_t, a, A_OUTFIT_BASE);
    o->outfit = AT(uint16_t, a, A_OUTFIT);
    o->scale = (uint16_t)AT(int32_t, a, A_SCALE_X);
    if (s_busyOk && ((char (__fastcall *)(void *))RF4(PUP_RVA_Npc_IsBusyOrInaccessible))(a)) o->flags |= PST_STUNNED;
    if (puppet_actor_dizzy(a)) o->flags |= PST_DIZZY;   /* stunfx: the dizzy tick (+0xA9F60) runs: the others draw the chicks */
    {   /* carry state is streamed so every peer can draw the body at the same carrier hand */
        uint8_t *cr = AT(uint8_t *, a, A_CARRIER), *t = AT(uint8_t *, a, A_TASK);
        int k = cr ? puppet_player_of(cr) : 0, me = mp_player_index();
        uint8_t id, gen;
        if (t && AT(void *, t, P_TASK_TICK) == RF4(PUP_RVA_Actor_TickWhileCarriedByMount)) {
            if (k) o->carrier = (uint8_t)(((me > 0 && k == me) ? 0 : k) + 1);
            else if (cr && monsters_carrier_key(cr, &id, &gen)) {
                o->carrier = (uint8_t)(PUPPET_CARRIER_MONSTER | id);
                o->mount_char = gen;
            }
        }
        /* The forwarded grab-slam path keeps its victim in monsters.c rather than setting A_CARRIER. */
        if (!o->carrier && monsters_grab_carrier_key(a, &id, &gen)) {
            o->carrier = (uint8_t)(PUPPET_CARRIER_MONSTER | id);
            o->mount_char = gen;
        }
    }
    if ((AT(uint32_t, a, A_STATUS_FLAGS) & SF_RIDING) && !o->carrier) {
        uint8_t *m = AT(uint8_t *, a, A_HELD_ENTITY);
        o->flags |= PST_RIDING;
        if (m) o->mount_char = (uint16_t)AT(uint32_t, m, 0x08);
    }
    stats = AT(uint8_t *, a, A_STATS);
    if (stats) {
        uint8_t *slot = AT(uint8_t *, a, A_SIGNAL_SLOT), *ent = AT(uint8_t *, a, A_HELD_ENTITY);
        int k;
        o->weapon = AT(uint16_t, stats, STATS_WEAPON);
        o->shield = AT(uint16_t, stats, STATS_SHIELD);
        o->accessory = AT(uint16_t, stats, STATS_ACCESSORY);
        /* the held-model hidden bits as last drawn (this runs before the tick chain) */
        if (slot)
            for (k = 0; k < 3; k++) {
                uint8_t *m = AT(uint8_t *, slot, s_slotOff[k]);
                if (m && (AT(uint32_t, m, N_FLAGS) & 1)) o->equip_hide |= s_hideBit[k];
            }
        /* the item held up (actor +0x1F0 is the eaten-food record, not this). Every way of taking an item
         * in hand ends in Player_AttachHeldItem (+0x172170): the bag's Hold (Inventory_OnContextMenuConfirm ->
         * Item_SpawnVisualTask + Player_OnNewToolEquippedPlayDrawAnim), picking one up from the ground or a
         * harvest (Player_PickUpOrCarry), a fishing catch, script gives, and the respawn after a load or a
         * stats reapply (Actor_ReapplyEquipmentAndRecomputeStats). It sets actor +0x108 = the item's visual
         * actor (+0x10 bit 0x10, record at +380 = equipment slot 0) and stats +178 = its id; a carried
         * non-item actor gets stats +178 = 1108 and is not sent. It ends when either goes: a throw
         * (Player_TickThrowItem +0x172CC0) zeroes +0x108, using up the last unit
         * (Player_DecrementItemStackAfterUse +0x16D1D0) zeroes both, a used unit of a stack lowers the
         * quantity in both records. While riding +0x108 is the mount. */
        if (AT(uint16_t, stats, STATS_HELD) && ent && !(o->flags & PST_RIDING) && (AT(uint32_t, ent, A_STATUS_FLAGS) & SF_ITEM)
            && (AT(uint16_t, ent, I_ITEM_RECORD) & 0x7FF))
            o->carried = AT(uint16_t, ent, I_ITEM_RECORD);   /* id | quantity << 11 */
        /* a carried actor that is no item, crate or furniture (those three are drawn by the carried item,
         * chests.c and grounditems.c): a glove-grabbed monster, a battle-seed plant (chars 349..358, status
         * 0x10000), a companion. Its own stream (monsters.c MK_STATES, companions.c) puts it at this player's
         * feet with height 0 (Actor_BeginCarryingHeldEntityWithCloth +0xEBBC0 zeroes it; the game draws it
         * at the hands through the node callback CarriedItem_TickSpriteFollowCarrier, which no stream
         * carries), so its char goes out here and the watchers lift it (puppet_lift_tick) */
        if (AT(uint16_t, stats, STATS_HELD) == HELD_NON_ITEM && ent && !(o->flags & PST_RIDING)
            && !(AT(uint32_t, ent, A_STATUS_FLAGS) & (SF_ITEM | SF_CRATE | SF_FURNITURE))
            && AT(uint8_t *, ent, A_TASK) && AT(void *, AT(uint8_t *, ent, A_TASK), P_TASK_TICK) == RF4(PUP_RVA_Actor_TickHeldItem))
            o->lifted = is_bird(ent) ? (uint16_t)(LIFTED_BIRD0 + bird_colour(ent)) : (uint16_t)AT(uint32_t, ent, 0x08);
    }
    charmodel_capture_anim(o);   /* an own-rig costume: the monster clip actually drawn, not the human one */
    return o->map;
}

void puppet_update(int peer, const PuppetState *s)
{
    Peer *p;
    uint32_t su, i;
    int16_t d = 0;
    if (peer < 1 || peer > PUPPET_MAX_PEERS || !s || s->version != PUPPET_STATE_VER) return;
    p = &s_peer[peer];
    if (p->any) {
        d = (int16_t)(s->seq - p->newest);
        if (d < -200) { memset(p->have, 0, sizeof p->have); p->any = 0; p->playValid = 0; }   /* sender restarted */
        else if (d <= -RING) return;                                                           /* too old */
    }
    su = p->any ? p->newestU + (uint32_t)(int32_t)d : SEQ_BASE + s->seq;
    i = su % RING;
    p->ring[i] = *s;
    p->ringU[i] = su;
    p->have[i] = 1;
    if (!p->any || d > 0) { p->newest = s->seq; p->newestU = su; p->rxTick = s_tick; }
    p->any = 1;
}

void puppet_forget_peer(int peer)
{
    Peer *p;
    if (peer < 1 || peer > PUPPET_MAX_PEERS) return;
    p = &s_peer[peer];
    despawn_peer(p, "peer left");
    p->mountWant = NULL;
    memset(p->have, 0, sizeof p->have);
    p->any = 0;
    p->playValid = 0;
}

int puppet_flags(int peer)
{
    const Peer *p;
    if (!s_ok || peer < 1 || peer > PUPPET_MAX_PEERS) return -1;
    p = &s_peer[peer];
    if (!p->any || s_tick - p->rxTick >= STALE_TICKS) return -1;
    return p->ring[p->newestU % RING].flags;
}

void *puppet_actor(int peer)
{
    const Body *b;
    if (!s_ok || peer < 1 || peer > PUPPET_MAX_PEERS || s_peer[peer].body < 0) return NULL;
    b = &s_body[s_peer[peer].body];
    return (b->actor && !b->dying) ? b->actor : NULL;
}

uint16_t puppet_capture_seq(void) { return s_capSeq; }

int puppet_fx_clock(int peer, uint16_t seq, double *past, void **body)
{
    const Peer *p;
    const Body *b;
    uint32_t su;
    *past = 0;
    *body = NULL;
    if (!s_ok || peer < 1 || peer > PUPPET_MAX_PEERS) return 0;
    p = &s_peer[peer];
    if (!p->any || !p->playValid || p->body < 0 || p->hide) return 0;
    b = &s_body[p->body];
    if (!b->actor || b->dying) return 0;
    su = p->newestU + (uint32_t)(int32_t)(int16_t)(seq - p->newest);   /* unwrapped like puppet_update */
    *past = p->play - (double)su;
    *body = b->actor;
    return 1;
}

int puppet_player_of(void *actor)
{
    int i;
    if (!s_ok || !actor) return 0;
    for (i = 1; i <= PUPPET_MAX_PEERS; i++)
        if (s_peer[i].body >= 0 && s_body[s_peer[i].body].actor == actor && !s_body[s_peer[i].body].dying) return i;
    return 0;
}

void puppet_set_mount(int peer, void *mount)
{
    Peer *p;
    if (!s_ok || peer < 1 || peer > PUPPET_MAX_PEERS) return;
    p = &s_peer[peer];
    p->mountWant = (uint8_t *)mount;
    if (p->body >= 0 && s_body[p->body].mount && s_body[p->body].mount != (uint8_t *)mount) unseat(&s_body[p->body]);
}

void puppet_mount_gone(void *mount)
{
    int i;
    if (!s_ok || !mount) return;
    for (i = 0; i < MAX_BODIES; i++) if (s_body[i].mount == (uint8_t *)mount) unseat(&s_body[i]);
    for (i = 1; i <= PUPPET_MAX_PEERS; i++) if (s_peer[i].mountWant == (uint8_t *)mount) s_peer[i].mountWant = NULL;
}

void puppet_tick(void)
{
    int i, fieldNow;
    uint16_t room;
    if (!s_ok) return;
    s_tick++;
    /* bodies destroyed behind our back (destroy wrapper clears p->body; this is a backstop) */
    fieldNow = field_ok();
    s_readyTicks = fieldNow ? s_readyTicks + 1 : 0;
    room = room_id();
    for (i = 1; i <= PUPPET_MAX_PEERS; i++) {
        Peer *p = &s_peer[i];
        const PuppetState *nw = p->any ? &p->ring[p->newestU % RING] : NULL;
        PuppetState c;
        float animTime;
        uint8_t *a;
        int want = fieldNow && nw && (s_tick - p->rxTick) < STALE_TICKS && (nw->flags & PST_IN_FIELD) && nw->map == room;

        if (p->body >= 0 && (!want || p->room != room)) despawn_peer(p, !fieldNow ? "field not ready" : "peer elsewhere / stale");
        if (!want) { p->playValid = 0; p->carrier = 0; p->carrierGen = 0; p->lifted = 0; continue; }
        advance_clock(p);
        if (!sample(p, &c, &animTime)) continue;
        if (p->body < 0) {
            if (s_readyTicks < SETTLE_TICKS || p->spawnFails > 3) continue;
            a = spawn_body(&c);
            if (!a) { p->spawnFails++; continue; }
            p->body = (int)(body_of(a) - s_body);
            p->room = room;
            p->animDirty = 1;
        }
        a = s_body[p->body].actor;
        apply_appearance(p, a, &c);
        /* the previous tick's position, as the game's movement leaves it: a damage number over an actor
         * (DamageNumber_Spawn's task, tick +0xC5B20) moves by x/y - this each frame; left at the spawn
         * spot it flew away at once, so no number over a puppet was ever seen (2026-10-21) */
        memcpy(a + A_PREV_POS, a + A_X, 12);
        AT(int32_t, a, A_X) = c.x;
        AT(int32_t, a, A_Y) = c.y;
        AT(int32_t, a, A_Z) = c.z;
        AT(int32_t, a, A_DEPTH) = c.depth;
        AT(int32_t, a, A_TILE_X) = c.tile_x;
        AT(int32_t, a, A_TILE_Y) = c.tile_y;
        AT(uint16_t, a, A_FACING) = c.facing;
        /* +0x9E follows the facing on a player: a held spell reads it every frame from its caster (Water Laser,
         * effect kind 8: EffectTask_InitArchive2127_Tick +0x1035D0 aims the beam at +0x9E + its offset). Left
         * at the spawn's 0 here, the other players saw the beam point down whatever way the caster faced. */
        AT(uint16_t, a, A_FACING2) = c.facing;
        AT(uint16_t, a, A_MODEL_YAW) = c.model_yaw;
        apply_anim(p, &s_body[p->body], a, &c, animTime);
        p->carrier = c.carrier;
        p->carrierGen = c.mount_char;
        p->lifted = c.lifted;
        apply_equipment(&s_body[p->body], a, &c);
        apply_carried(&s_body[p->body], a, (c.flags & PST_RIDING) ? 0 : c.carried);
        place_hands(&s_body[p->body]);
        /* riding: seated on the mount's companion puppet (companions.c) when there is one with the right
         * char id, otherwise hidden (the riding clip would float in the air) */
        {
            Body *b = &s_body[p->body];
            uint8_t *m = (c.flags & PST_RIDING) ? p->mountWant : NULL;
            if (m && c.mount_char && (uint16_t)AT(uint32_t, m, 0x08) != c.mount_char) m = NULL;
            if (m) seat(b, m); else unseat(b);
            /* a cutscene here (not a plain talk): the other players are not in it */
            p->hide = (c.flags & PST_HIDDEN) || ((c.flags & PST_RIDING) && !b->mount) || own_scene();
            puppet_dizzy_show(a, (c.flags & PST_DIZZY) != 0, !p->hide);   /* stunfx: the dizzy chicks */
        }
    }
    {   /* a fault in the marker code turns the markers off, never the puppets */
        static int faulted;
        if (!faulted) {
            __try { mm_tick(); }
            __except (mp_fault_filter(GetExceptionInformation(), "puppet", "the other players' minimap markers", "markers off for this session")) {
                faulted = 1; s_mmOk = 0; mm_forget();
            }
        }
    }
}

void puppet_world_unloading(void)
{
    int i;
    /* the task tree is torn down by the game; puppet_destroy still runs for each body and frees
     * its Body entry. Only drop the peer links here. */
    for (i = 1; i <= PUPPET_MAX_PEERS; i++) { s_peer[i].body = -1; s_peer[i].playValid = 0; s_peer[i].mountWant = NULL; }
    for (i = 0; i < MAX_BODIES; i++) if (s_body[i].actor) s_body[i].dying = 1;
    s_readyTicks = 0;
    /* markers: hidden while their minimap still exists (mp.c's echo mode calls this every frame while
     * puppets are off); forgotten by mm_tick once the minimap is gone or the world is down */
    if (s_mmTask && RF4V(uint8_t *, PUP_RVA_g_minimapTask) == s_mmTask && !(gsf() & GSF_TITLE_OR_COOP))
        for (i = 1; i <= PUPPET_MAX_PEERS; i++) mm_hide(s_mark[i].w);
}

/* ---------------------------------------------------------------- mode=local echo */

void puppet_local_echo(int delay, int32_t dx_q12)
{
    static PuppetState hist[64];
    static uint32_t n;
    PuppetState s;
    if (delay < 0) delay = 0;
    if (delay > 60) delay = 60;
    puppet_capture(&hist[n % 64]);
    n++;
    if (n <= (uint32_t)delay) return;
    s = hist[(n - 1 - delay) % 64];
    s.x += dx_q12;
    puppet_update(1, &s);
}
