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
 * No exe code is patched. See docs_puppet.md for the evidence behind every RVA and offset. */
#include <windows.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>
#include "rf4s.h"
#include "patch.h"
#include "puppet.h"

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

/* first bytes of each function we call (checked once by puppet_install) */
static const struct { uint32_t rva; uint8_t b[10]; const char *name; } s_sig[] = {
    { PUP_RVA_Player_CreatePlayerActorTask,       {0x41,0x56,0x48,0x83,0xEC,0x40,0xB2,0x3E,0xE8,0x43}, "Player_CreatePlayerActorTask" },
    { PUP_RVA_Player_DestroyPlayerActorTask,      {0x48,0x89,0x5C,0x24,0x08,0x57,0x48,0x83,0xEC,0x20}, "Player_DestroyPlayerActorTask" },
    { PUP_RVA_Actor_PreTickFrameCleanupAndDecay,  {0x48,0x89,0x5C,0x24,0x18,0x48,0x89,0x74,0x24,0x20}, "Actor_PreTickFrameCleanupAndDecay" },
    { PUP_RVA_Actor_SyncSceneNodeTransformAndAnim,{0x40,0x55,0x56,0x57,0x48,0x8D,0x6C,0x24,0xE0,0x48}, "Actor_SyncSceneNodeTransformAndAnim" },
    { PUP_RVA_Actor_ApplyAnimArchiveToWidget,     {0x48,0x85,0xC9,0x0F,0x84,0x6B,0x03,0x00,0x00,0x55}, "Actor_ApplyAnimArchiveToWidget" },
    { PUP_RVA_nsFileArchive_Load,                 {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x6C,0x24,0x10}, "nsFileArchive_Load" },
    { PUP_RVA_nsFileArchive_Release,              {0x40,0x53,0x57,0x41,0x56,0x48,0x83,0xEC,0x40,0x48}, "nsFileArchive_Release" },
    { PUP_RVA_Resource_AttachToTask,              {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x74,0x24,0x10}, "Resource_AttachToTask" },
};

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
#define M_RATE              384    /* float, frames per tick */
#define M_TIME_PREV         388
#define M_TIME              392    /* float, current clip time */
#define M_FLAG_LOOP         0x4

#define STATS_WEAPON        180    /* u16 equipped weapon item id */

#define CF_LEST             0x8000000u
#define CF_DYING            0x40000000u
#define GSF_TITLE_OR_COOP   0x401000u  /* code skips gameplay while either bit is set */

/* ---------------------------------------------------------------- tuning */
#define RING                32     /* received states kept per peer */
#define INTERP_DELAY        4      /* render this many sender ticks behind the newest state */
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

typedef struct {
    uint8_t *actor;            /* NULL = free entry */
    int      dying;            /* kill flag set, destroy not seen yet */
    uint16_t keep[KEEP_CLIPS]; /* clip ids we hold an extra reference to (released in the destroy) */
    int      nkeep;
} Body;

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
    int      body;             /* index into s_body, -1 = none */
    uint16_t room;             /* room the body was spawned in */
    int      animDirty;        /* reapply the clip (new model) */
    int      hide;             /* sender hidden, or a scene runs here */
    uint32_t spawnFails;
} Peer;

static int      s_ok;              /* puppet_install passed */
static uint32_t s_tick;
static uint16_t s_capSeq;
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

/* ---------------------------------------------------------------- body bookkeeping */

static Body *body_of(void *actor)
{
    int i;
    for (i = 0; i < MAX_BODIES; i++) if (actor && s_body[i].actor == actor) return &s_body[i];
    return NULL;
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
    ((ActorFn)RF4(PUP_RVA_Actor_SyncSceneNodeTransformAndAnim))(actor);
    {
        int i;
        for (i = 1; i <= PUPPET_MAX_PEERS; i++)
            if (s_peer[i].body >= 0 && s_body[s_peer[i].body].actor == a && s_peer[i].hide)
                AT(uint32_t, node, N_FLAGS) |= 1;   /* the sync cleared it; the renderer runs after the tick */
    }
}

/* destroy: Player_DestroyPlayerActorTask zeroes g_playerActor[inner+8] (a companion's slot, or
 * nothing), Actor_DestroyAndFreeResources runs Save_SerializePlayerEquipment (writes the puppet's
 * stats into the LOCAL player's 100-byte record) and Player_ClearEquippedToolSprites marks the
 * HUD's tool sprites. Snapshot and restore all three around the original. */
static void __fastcall puppet_destroy(void *actor, void *arg)
{
    void *pa[3], *pi[3], *menu;
    uint8_t rec[100];
    Body *b = body_of(actor);
    int i;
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
    if (s->anim && s->anim < 0x8000 && (s->anim != cur || p->animDirty)) {
        /* load the new clip before releasing the old one, so a shared archive never drops to 0 refs */
        void *arc = ((LoadFn)RF4(PUP_RVA_nsFileArchive_Load))(s->anim, 0x40, 0, 0);
        if (arc) {
            AT(uint32_t, a, A_ANIM_ID) = s->anim;
            ((ApplyAnimFn)RF4(PUP_RVA_Actor_ApplyAnimArchiveToWidget))(model, arc);
            if (cur) ((ReleaseFn)RF4(PUP_RVA_nsFileArchive_Release))((int)cur, 0);
            keep_clip(b, s->anim);
        }
        p->animDirty = 0;
    }
    AT(int32_t, a, A_ACTION_STATE) = s->action_state;
    if (s->flags & PST_ANIM_LOOP) AT(uint32_t, model, N_FLAGS) |= M_FLAG_LOOP;
    else AT(uint32_t, model, N_FLAGS) &= ~M_FLAG_LOOP;
    /* Sprite_Tick3DAnimations_Type1 (run by the sync in our post-tick) adds the rate and samples,
     * so pre-subtract it: the drawn pose is exactly time t. A zero rate skips sampling entirely. */
    if (rate == 0.0f) rate = 1.0f / 1024;
    AT(float, model, M_RATE) = rate;
    AT(float, model, M_TIME) = t - rate;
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

/* One sender tick per local tick, steered toward newest - INTERP_DELAY (60 Hz on both sides, so
 * this only absorbs jitter and clock drift). */
static void advance_clock(Peer *p)
{
    double target = (double)p->newestU - INTERP_DELAY, err;
    if (!p->playValid) { p->play = target; p->playValid = 1; return; }
    p->play += 1.0;
    err = target - p->play;
    if (err > 30.0 || err < -30.0) p->play = target;   /* resync after a stall */
    else p->play += err * 0.05;                        /* drift toward the target delay */
    if (p->play > (double)p->newestU) p->play = (double)p->newestU;   /* never extrapolate */
}

/* ---------------------------------------------------------------- API */

int puppet_install(void)
{
    int i;
    s_ok = 0;
    for (i = 0; i < (int)(sizeof s_sig / sizeof s_sig[0]); i++) {
        if (memcmp(RF4(s_sig[i].rva), s_sig[i].b, sizeof s_sig[i].b)) {
            mp_log("puppet: %s at +%X has unexpected bytes; puppets disabled", s_sig[i].name, s_sig[i].rva);
            return 0;
        }
    }
    for (i = 0; i <= PUPPET_MAX_PEERS; i++) { memset(&s_peer[i], 0, sizeof s_peer[i]); s_peer[i].body = -1; }
    memset(s_body, 0, sizeof s_body);
    s_ok = 1;
    mp_log("puppet: installed (state %u bytes)", (unsigned)sizeof(PuppetState));
    return 1;
}

int puppet_capture(PuppetState *o)
{
    uint8_t *a = (uint8_t *)party()[0], *model, *node, *stats;
    int32_t tx, ty;
    memset(o, 0, sizeof *o);
    o->version = PUPPET_STATE_VER;
    o->seq = ++s_capSeq;
    if (!a || !world_ok()) return 0;
    o->map = room_id();
    if (field_ok()) o->flags |= PST_IN_FIELD;
    if (RF4V(void *, PUP_RVA_g_currentScene)) o->flags |= PST_BUSY;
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
    o->model_res = (uint16_t)AT(uint32_t, a, A_MODEL_RES);
    o->model_base = AT(uint16_t, a, A_MODEL_BASE);
    o->anim_base = AT(uint16_t, a, A_ANIM_BASE);
    o->outfit_base = (uint16_t)AT(int32_t, a, A_OUTFIT_BASE);
    o->outfit = AT(uint16_t, a, A_OUTFIT);
    o->scale = (uint16_t)AT(int32_t, a, A_SCALE_X);
    /* held_item: not captured yet (actor +0x1F0, DESIGN's "held item", is cleared by the food-buff
     * timer in Actor_PreTickFrameCleanupAndDecay, so it looks like the eaten-food record) */
    stats = AT(uint8_t *, a, A_STATS);
    if (stats) o->weapon = AT(uint16_t, stats, STATS_WEAPON);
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
    memset(p->have, 0, sizeof p->have);
    p->any = 0;
    p->playValid = 0;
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
        if (!want) { p->playValid = 0; continue; }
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
        AT(int32_t, a, A_X) = c.x;
        AT(int32_t, a, A_Y) = c.y;
        AT(int32_t, a, A_Z) = c.z;
        AT(int32_t, a, A_DEPTH) = c.depth;
        AT(int32_t, a, A_TILE_X) = c.tile_x;
        AT(int32_t, a, A_TILE_Y) = c.tile_y;
        AT(uint16_t, a, A_FACING) = c.facing;
        AT(uint16_t, a, A_MODEL_YAW) = c.model_yaw;
        apply_anim(p, &s_body[p->body], a, &c, animTime);
        p->hide = (c.flags & PST_HIDDEN) || RF4V(void *, PUP_RVA_g_currentScene) != NULL;
    }
}

void puppet_world_unloading(void)
{
    int i;
    /* the task tree is torn down by the game; puppet_destroy still runs for each body and frees
     * its Body entry. Only drop the peer links here. */
    for (i = 1; i <= PUPPET_MAX_PEERS; i++) { s_peer[i].body = -1; s_peer[i].playValid = 0; }
    for (i = 0; i < MAX_BODIES; i++) if (s_body[i].actor) s_body[i].dying = 1;
    s_readyTicks = 0;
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
