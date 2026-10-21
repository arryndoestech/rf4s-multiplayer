/* barnsync.c: barn and farm monsters shown where the host has them. See barnsync.h and DESIGN.md
 * ("Barn and farm monsters").
 *
 * Game structures (RF4S.exe IDB, read-only):
 *   g_farmMonsterMng (+0xE9ABE0) -> mng: +251 u8 live slot count, +256 11 x slot work* (NULL = free).
 *   FarmMonsterMng_Tick (+0x1E4540) spawns a record whose current room (+22) is g_currentRoomId and
 *   that has no actor here (+32 0x80, a per-PC bit) with Actor_SpawnByCharId(main, species, record) and
 *   MonsterFarm_SpawnMonsterActorAtSlot (+0x1E4830): a child task of the actor's task, tick
 *   MonsterFarm_TickMonsterSlot (+0x1E4A10), work = the slot: +0 Actor_t*, +21 u8 record index
 *   (MonsterFarm_ResolveRecordFromActor +0x1E4BF0 reads the same layout). The slot tick despawns the
 *   actor (task gone, or control +0x238 0x40000000 = not on this room: record x/y = position >> 12),
 *   runs MonsterFarm_TickIdleBehaviorAI (+0x1E4C50; wander via MonsterFarm_TickWanderStateMachine
 *   +0x1E52A0: velocity +0x70/+0x74 only) while the record is idle at home, and shows the weak / asleep
 *   emotes. On the farm, the roster task (MonsterRoster_TickActiveMonsterSlotProcessor +0x17F780 ->
 *   FarmMonster_TickFarmWorkStateMachine +0x17F8F0 -> FarmMonster_TickFieldSweepToolUse +0x180090)
 *   walks the actor (Npc_WalkTowardFacing: velocity) and starts the tool clip only while the actor's
 *   state tick is Actor_StateTick_Idle (+0x15FA70) or its wrapper (+0x15FA50), or its action state
 *   +0x1CC is 14 (the tool clip).
 *   Actor (Actor_t): task +0x38 state tick, +0x40 post-tick (Actor_PostTickEnvironmentalAndStatusDamage
 *   +0xA0530 or a species' own one that calls it), +0x50 destroy; +0x10 status (0x200 party, 0x4000 rides,
 *   0x8000 is ridden), +0x48 anim-end callback, +0x58/+0x5C/+0x50 x/y/z Q12, +0x70 velocity, +0x7C push,
 *   +0x9C facing, +0x9E target facing (the idle AI and the pet handler turn it), +0xA2 model yaw,
 *   +0x1D0 clip archive (one ref owned), +0x1E6 i16 farm record (Actor_SpawnByCharId's a3).
 *   Player interaction: actor +0x1A8 (inner) +1280 = the nearest interaction candidate this frame
 *   (Player_HitCb_TrackNearestInteractTarget +0x1675B0; the give and brush target, read by
 *   Player_TickFieldInteraction +0x166770 and Player_TickBrushOrShearPet +0x174DA0). The player's task
 *   tick is Player_TickIdle (+0x1701A0) or Player_TickMounted (+0x1796B0) while it roams
 *   (Player_IsIdleOrMounted +0x16F360); anything else while that candidate is a barn actor = this
 *   player is busy with it (brush wind-up, give, the talk wait).
 * The actor task's tick, post-tick, destroy and the actor's anim-end callback are swapped at runtime
 * while it follows the stream (no code bytes change). companions.c swaps the same three task pointers
 * while another player has the record out: it saves ours and puts them back, so a foreign post-tick
 * here means "suspended over us" and nothing is touched until ours is back. */
#include <windows.h>
#include <string.h>
#include <stdlib.h>
#include "rf4s.h"
#include "patch.h"
#include "monsters.h"
#include "adaptdelay.h"
#include "charmodel.h"
#include "barnsync.h"

int mp_peer_synced(int peer);   /* mp.c (grounditems.h): that player shares this PC's world right now */

/* ---------------------------------------------------------------- RF4S.exe RVAs */
#define BS_RVA_g_playerActor            0xE15078  /* Actor_t*[3] */
#define BS_RVA_g_currentMapTask         0xE15188
#define BS_RVA_g_globalGameStateFlags   0xE94F6C
#define BS_RVA_g_currentRoomId          0x9EC578
#define BS_RVA_g_farmMonsterMng         0xE9ABE0  /* -> mng: +256 11 x slot work* (slot +0 Actor_t*, +21 record) */

#define BS_RVA_Actor_StateTick_Idle         0x15FA70  /* a barn actor's state tick (compared, restored as the fallback) */
#define BS_RVA_Actor_StateTick_IdleWrap     0x15FA50  /* its wrapper (IDB: ICF-folded name); FarmMonster_TickFieldSweepToolUse accepts both */
#define BS_RVA_Actor_PostTickEnvironmental  0xA0530   /* Actor_AllocTask's default post-tick (fallback) */
#define BS_RVA_Actor_DestroyAndFreeResources 0x9EDC0  /* Actor_AllocTask's default destroy (fallback) */
#define BS_RVA_Actor_TickPendingDestroy     0xA1850   /* Task_MarkForDestruction's tick */
#define BS_RVA_MonsterFarm_TickMonsterSlot  0x1E4A10  /* the slot layout (+21 record) is relied on */
#define BS_RVA_MonsterFarm_ResolveRecord    0x1E4BF0  /* MonsterFarm_ResolveRecordFromActor: mng +256, slot +21 */
#define BS_RVA_Player_TickIdle              0x1701A0  /* compared */
#define BS_RVA_Player_TickMounted           0x1796B0  /* compared */
#define BS_RVA_nsFileArchive_Load           0x241A50  /* (index, 0x40, -, -) */
#define BS_RVA_nsFileArchive_Release        0x241B80  /* (index, 0) */
#define BS_RVA_Actor_ApplyAnimArchiveToWidget 0x1B6390 /* (model, archive) */

static const struct { uint32_t rva; uint8_t n; uint8_t b[16]; const char *name; } s_sig[] = {
    { BS_RVA_Actor_StateTick_Idle,          16, {0x40,0x53,0x48,0x83,0xEC,0x20,0x48,0x8B,0xD9,0x8B,0x49,0x10,0x84,0xC9,0x0F,0x88}, "Actor_StateTick_Idle" },
    { BS_RVA_Actor_StateTick_IdleWrap,      10, {0x40,0x53,0x48,0x83,0xEC,0x20,0x48,0x8B,0xD9,0xE8}, "Actor_StateTick_Idle wrapper" },
    { BS_RVA_Actor_PostTickEnvironmental,   16, {0x40,0x57,0x48,0x83,0xEC,0x40,0xF6,0x81,0x3C,0x02,0x00,0x00,0x04,0x48,0x8B,0xF9}, "Actor_PostTickEnvironmentalAndStatusDamage" },
    { BS_RVA_Actor_DestroyAndFreeResources, 16, {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x6C,0x24,0x10,0x48,0x89,0x74,0x24,0x18,0x57}, "Actor_DestroyAndFreeResources" },
    { BS_RVA_MonsterFarm_TickMonsterSlot,   16, {0x48,0x89,0x5C,0x24,0x08,0x57,0x48,0x83,0xEC,0x20,0x0F,0xB6,0x41,0x15,0x48,0x8B}, "MonsterFarm_TickMonsterSlot" },
    { BS_RVA_MonsterFarm_ResolveRecord,     16, {0x48,0x8B,0x05,0xE9,0x5F,0xCB,0x00,0x45,0x33,0xC9,0x4C,0x8B,0xC1,0x48,0x8D,0x90}, "MonsterFarm_ResolveRecordFromActor" },
    { BS_RVA_Player_TickIdle,               10, {0x48,0x89,0x5C,0x24,0x18,0x57,0x48,0x83,0xEC,0x20}, "Player_TickIdle" },
    { BS_RVA_Player_TickMounted,            10, {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x74,0x24,0x10}, "Player_TickMounted" },
    { BS_RVA_nsFileArchive_Load,            10, {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x6C,0x24,0x10}, "nsFileArchive_Load" },
    { BS_RVA_nsFileArchive_Release,         10, {0x40,0x53,0x57,0x41,0x56,0x48,0x83,0xEC,0x40,0x48}, "nsFileArchive_Release" },
    { BS_RVA_Actor_ApplyAnimArchiveToWidget,10, {0x48,0x85,0xC9,0x0F,0x84,0x6B,0x03,0x00,0x00,0x55}, "Actor_ApplyAnimArchiveToWidget" },
};

/* ---------------------------------------------------------------- struct offsets */
#define T_FLAGS        0x20       /* Task_t: 0x100 kill */
#define T_TICK         0x38       /* must stay non-NULL or the scheduler skips pre/post too */
#define T_POST_TICK    0x40
#define T_DESTROY      0x50
#define TF_KILL        0x100u

#define A_TASK         0x000
#define A_CHAR         0x008
#define A_STATUS       0x010      /* 0x200 party, 0x4000 rides, 0x8000 is ridden */
#define A_NODE         0x018      /* +8 bit 0 hidden */
#define A_MODEL        0x020      /* +8 bit 0x4 loop, +384 rate, +392 time */
#define A_CB_ANIM_END  0x048
#define A_Z            0x050
#define A_X            0x058
#define A_Y            0x05C
#define A_PREV         0x064
#define A_VEL          0x070
#define A_DRIFT        0x07C      /* x, y push accumulators */
#define A_FACING       0x09C
#define A_FACING_TGT   0x09E
#define A_MODEL_YAW    0x0A2
#define A_INNER        0x1A8      /* player: ActorInner_t* */
#define A_ANIM_ID      0x1D0
#define A_FARM_SLOT    0x1E6      /* i16: farm record, -1 none */
#define IN_CANDIDATE   1280       /* ActorInner +1280: the interaction candidate */
#define N_FLAGS        0x008
#define M_FLAG_LOOP    0x4u
#define M_RATE         384
#define M_TIME         392

#define SF_PARTY       0x200u
#define SF_RIDING      0x4000u
#define SF_RIDDEN      0x8000u

#define MNG_SLOTS      0x100      /* mng +256 */
#define SLOT_RECORD    21
#define FARM_RECORDS   200

#define GSF_FADE_      0x8000000u
#define GSF_ARRIVING_  0x800000u
#define GSF_NOT_GAME   0x401000u

#define AT(T, p, off) (*(T *)((uint8_t *)(p) + (off)))

typedef void  (__fastcall *ActorFn)(void *actor);
typedef void  (__fastcall *DestroyFn)(void *actor, void *arg);
typedef void  (__fastcall *ApplyAnimFn)(void *model, void *archive);
typedef void *(__fastcall *LoadFn)(int index, int flags, int64_t a3, int64_t a4);
typedef void  (__fastcall *ReleaseFn)(int index, int a2);

/* ---------------------------------------------------------------- tuning */
#define SEND_EVERY     2          /* host ticks between messages (30 Hz) */
#define RING           8          /* samples per record */
#define INTERP_DELAY   6          /* start: play this many host ticks behind the newest stamp (adaptdelay.h) */
#define DELAY_LO       (SEND_EVERY + 0.5)
#define DELAY_HI       15.0
#define STREAM_STALE   30         /* no message for this long: every barn actor is simulated here again */
#define REC_STALE      15         /* a record missing from the messages this long: that one is local again */
#define PASS_LINGER    45         /* an interaction counts this long after it ended (the monster stays turned) */
#define BLEND_TICKS    20         /* entering FOLLOW: slide from where the local one stood */
#define TELEPORT_Q12   (64 << 12)
#define KEEP_CLIPS     6
#define MAX_HOOK       24         /* followed (+ detaching / orphaned) actors */

typedef struct { uint32_t stamp; uint8_t have; BarnState s; } Ent;

typedef struct {
    uint8_t  *actor, *task;       /* actor NULL = free entry */
    void     *origTick, *origPost, *origAnimEnd;
    DestroyFn origDestroy;
    int       orphan;             /* world torn down: only the destroy chain is left */
    int       detaching;          /* wants to give the actor back, but a foreign post-tick sits over ours */
    int16_t   record;
    int32_t   fromX, fromY;       /* blend start */
    int       blend;              /* post-ticks of blend left */
    uint16_t  keep[KEEP_CLIPS];
    int       nkeep;
} Hook;

static int       s_ok;
static uint32_t  s_tick;
static uint8_t  *s_imgLo, *s_imgHi;     /* RF4S.exe image: the game's own task pointers live here */
static Hook      s_hook[MAX_HOOK];
static uint8_t  *s_mng;                 /* g_farmMonsterMng the hooks belong to */
/* guest: the host's stream */
static Ent       s_ring[FARM_RECORDS][RING];
static uint32_t  s_recSeen[FARM_RECORDS];   /* s_tick of the newest message that had the record */
static uint16_t  s_streamRoom;
static uint32_t  s_streamPlace;
static uint32_t  s_newest, s_lastRx;
static int       s_haveNewest;
static double    s_play;
static int       s_playValid;
static AdaptDelay s_ad;
static uint32_t  s_passUntil[FARM_RECORDS]; /* this player interacted with the record's actor until then */
static uint32_t  s_scenePassUntil;
static uint32_t  s_follows, s_logAt;

/* ---------------------------------------------------------------- helpers */

static uint8_t **party(void)  { return (uint8_t **)RF4(BS_RVA_g_playerActor); }
static uint32_t gsf(void)     { return RF4V(uint32_t, BS_RVA_g_globalGameStateFlags); }
static uint16_t room_id(void) { return RF4V(uint16_t, BS_RVA_g_currentRoomId); }
static uint8_t *mng(void)     { return RF4V(uint8_t *, BS_RVA_g_farmMonsterMng); }

static int field_ok(void)
{
    return mp_world_ready() && party()[0] && RF4V(void *, BS_RVA_g_currentMapTask)
        && !(gsf() & (GSF_ARRIVING_ | GSF_NOT_GAME | GSF_FADE_));
}

static int in_image(const void *p) { return (const uint8_t *)p >= s_imgLo && (const uint8_t *)p < s_imgHi; }

static int task_killed(const uint8_t *a)
{
    const uint8_t *t = a ? AT(uint8_t *, a, A_TASK) : NULL;
    return !t || (AT(uint32_t, t, T_FLAGS) & TF_KILL) || AT(void *, t, T_TICK) == RF4(BS_RVA_Actor_TickPendingDestroy);
}

static int idle_tick(const void *f)
{
    return f == RF4(BS_RVA_Actor_StateTick_Idle) || f == RF4(BS_RVA_Actor_StateTick_IdleWrap);
}

/* the live barn actor of mng slot j and its record, or NULL */
static uint8_t *slot_actor(uint8_t *m, int j, int *rec)
{
    uint8_t *sw = AT(uint8_t *, m, MNG_SLOTS + 8 * j), *a;
    int r;
    if (!sw || !(a = AT(uint8_t *, sw, 0)) || task_killed(a)) return NULL;
    r = AT(uint8_t, sw, SLOT_RECORD);
    if (r >= FARM_RECORDS || AT(int16_t, a, A_FARM_SLOT) != r) return NULL;
    *rec = r;
    return a;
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
        ((ReleaseFn)RF4(BS_RVA_nsFileArchive_Release))(h->keep[0], 0);
        memmove(h->keep, h->keep + 1, sizeof h->keep[0] * (KEEP_CLIPS - 1));
        h->nkeep--;
    }
    ((LoadFn)RF4(BS_RVA_nsFileArchive_Load))(id, 0x40, 0, 0);
    h->keep[h->nkeep++] = id;
}

static void release_clips(Hook *h)
{
    int i;
    for (i = 0; i < h->nkeep; i++) ((ReleaseFn)RF4(BS_RVA_nsFileArchive_Release))(h->keep[i], 0);
    h->nkeep = 0;
}

/* ---------------------------------------------------------------- guest: the play clock and samples */

static void stream_reset(void)
{
    memset(s_ring, 0, sizeof s_ring);
    memset(s_recSeen, 0, sizeof s_recSeen);
    s_haveNewest = 0;
    s_playValid = 0;
}

static int stream_fresh(void)
{
    return s_haveNewest && s_tick - s_lastRx < STREAM_STALE && s_streamRoom == room_id()
        && s_streamPlace == monsters_place_key() && mp_peer_synced(0);
}

static void advance_clock(void)
{
    double target, err;
    if (!s_haveNewest) return;
    if (s_ad.d <= 0) ad_reset(&s_ad, INTERP_DELAY);
    target = (double)s_newest - s_ad.d;
    if (!s_playValid) { s_play = target; s_playValid = 1; return; }
    s_play += 1.0;
    err = target - s_play;
    if (err > 30.0 || err < -30.0) s_play = target;
    else s_play += err * 0.05;
    ad_note(&s_ad, (double)s_newest - s_play, DELAY_LO, DELAY_HI);
    if (s_play > (double)s_newest) s_play = (double)s_newest;
}

/* A = the newest sample at or before the play clock (else the oldest), B = the next one (as npcs.c) */
static int sample(int r, BarnState *out, float *animTime)
{
    const Ent *A = NULL, *B = NULL;
    int i;
    float t;
    if (r < 0 || r >= FARM_RECORDS || !s_playValid) return 0;
    for (i = 0; i < RING; i++) {
        const Ent *e = &s_ring[r][i];
        if (!e->have) continue;
        if ((double)e->stamp <= s_play) { if (!A || (int32_t)(e->stamp - A->stamp) > 0) A = e; }
        else if (!B || (int32_t)(e->stamp - B->stamp) < 0) B = e;
    }
    if (!A) { A = B; B = NULL; }
    if (!A) return 0;
    *out = A->s;
    *animTime = A->s.anim_time;
    if (!B) return 1;
    t = (float)((s_play - (double)A->stamp) / (double)(B->stamp - A->stamp));
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    if (abs(B->s.x - A->s.x) > TELEPORT_Q12 || abs(B->s.y - A->s.y) > TELEPORT_Q12) {
        if (t >= 0.5f) { *out = B->s; *animTime = B->s.anim_time; }
        return 1;
    }
    if (t >= 0.5f) *out = B->s;
    out->x = A->s.x + (int32_t)((float)(B->s.x - A->s.x) * t);
    out->y = A->s.y + (int32_t)((float)(B->s.y - A->s.y) * t);
    out->z = A->s.z + (int32_t)((float)(B->s.z - A->s.z) * t);
    out->facing = (uint16_t)(A->s.facing + (int16_t)((float)(int16_t)(B->s.facing - A->s.facing) * t));
    if (A->s.anim == B->s.anim && B->s.anim_time >= A->s.anim_time) *animTime = A->s.anim_time + (B->s.anim_time - A->s.anim_time) * t;
    else *animTime = (t >= 0.5f) ? B->s.anim_time : A->s.anim_time;
    return 1;
}

/* ---------------------------------------------------------------- the actor hooks */

static void apply_follow(Hook *h, uint8_t *a)
{
    BarnState s;
    float animTime, rate;
    uint8_t *model = AT(uint8_t *, a, A_MODEL);
    if (!sample(h->record, &s, &animTime) || s.char_id != (uint16_t)AT(uint32_t, a, A_CHAR)) return;
    if (h->blend > 0) {   /* slide in from where this PC's copy stood */
        float k = 1.0f - (float)h->blend / (float)(BLEND_TICKS + 1);
        s.x = h->fromX + (int32_t)((float)(s.x - h->fromX) * k);
        s.y = h->fromY + (int32_t)((float)(s.y - h->fromY) * k);
        h->blend--;
    }
    memcpy(a + A_PREV, a + A_X, 8);
    AT(int32_t, a, A_X) = s.x;
    AT(int32_t, a, A_Y) = s.y;
    AT(int32_t, a, A_Z) = s.z;
    AT(uint16_t, a, A_FACING) = AT(uint16_t, a, A_FACING_TGT) = s.facing;
    AT(uint16_t, a, A_MODEL_YAW) = s.model_yaw;
    if (!model) return;
    /* the clip, as monsters.c's mirrors: load the new one before releasing the old (+0x1D0 owns one ref).
     * The action state +0x1CC is not written: the farm roster here reads 14 as "my tool clip ran".
     * A received file index: nsFileArchive_Load range-checks nothing, and only a clip file is a clip. */
    if (s.anim && s.anim < 0x8000 && s.anim != (uint16_t)AT(uint32_t, a, A_ANIM_ID) && charmodel_is_clip_file(s.anim)) {
        uint32_t cur = AT(uint32_t, a, A_ANIM_ID);
        void *arc = ((LoadFn)RF4(BS_RVA_nsFileArchive_Load))(s.anim, 0x40, 0, 0);
        if (arc) {
            AT(uint32_t, a, A_ANIM_ID) = s.anim;
            ((ApplyAnimFn)RF4(BS_RVA_Actor_ApplyAnimArchiveToWidget))(model, arc);
            if (cur) ((ReleaseFn)RF4(BS_RVA_nsFileArchive_Release))((int)cur, 0);
            keep_clip(h, s.anim);
        }
    }
    if (s.flags & BSF_LOOP) AT(uint32_t, model, N_FLAGS) |= M_FLAG_LOOP;
    else AT(uint32_t, model, N_FLAGS) &= ~M_FLAG_LOOP;
    rate = s.rate_q8 / 256.0f;
    if (rate == 0.0f) rate = 1.0f / 1024;
    AT(float, model, M_RATE) = rate;
    AT(float, model, M_TIME) = animTime - rate;   /* the post-tick's advance lands on animTime */
}

/* state tick while following: parked (no local state, no local clip). Called for an actor that does not
 * follow (companions.c put our pointer back after we let go, or an orphan): the game's tick back, run. */
static void __fastcall bs_tick(void *actor)
{
    Hook *h = hook_of(actor);
    uint8_t *t = AT(uint8_t *, actor, A_TASK);
    ActorFn orig;
    if (h && !h->orphan && !h->detaching) return;
    orig = (ActorFn)((h && h->origTick) ? h->origTick : RF4(BS_RVA_Actor_StateTick_Idle));
    if (t && AT(void *, t, T_TICK) == (void *)bs_tick) AT(void *, t, T_TICK) = (void *)orig;
    orig(actor);
}

static void __fastcall bs_noop(void *actor) { (void)actor; }

static void __fastcall bs_posttick(void *actor)
{
    uint8_t *a = (uint8_t *)actor;
    Hook *h = hook_of(a);
    ActorFn orig = (ActorFn)((h && h->origPost) ? h->origPost : RF4(BS_RVA_Actor_PostTickEnvironmental));
    if (h && !h->orphan && !h->detaching && !task_killed(a)) {
        memset(a + A_VEL, 0, 12);      /* the local idle AI and field work only steer by velocity */
        memset(a + A_DRIFT, 0, 8);     /* pushes from local bodies never move it */
        __try { apply_follow(h, a); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    orig(actor);   /* the game's own post-tick: node sync, body and interaction volumes (talk, brush, give) */
}

static void __fastcall bs_destroy(void *actor, void *arg)
{
    Hook *h = hook_of(actor);
    DestroyFn orig = (h && h->origDestroy) ? h->origDestroy : (DestroyFn)RF4(BS_RVA_Actor_DestroyAndFreeResources);
    if (h) {
        uint8_t *t = h->task;
        if (t && !h->orphan) {   /* the originals back before the original tears the task down */
            if (AT(void *, t, T_TICK) == (void *)bs_tick) AT(void *, t, T_TICK) = h->origTick;
            if (AT(void *, t, T_POST_TICK) == (void *)bs_posttick) AT(void *, t, T_POST_TICK) = h->origPost;
            if (AT(void *, t, T_DESTROY) == (void *)bs_destroy) AT(void *, t, T_DESTROY) = (void *)h->origDestroy;
            if (AT(void *, actor, A_CB_ANIM_END) == (void *)bs_noop) AT(void *, actor, A_CB_ANIM_END) = h->origAnimEnd;
        }
        release_clips(h);
        memset(h, 0, sizeof *h);
    }
    orig(actor, arg);
}

/* Start following: only an actor whose task carries the game's own pointers (nobody else wraps it) and
 * whose state tick is the idle one (not hit, carried, knocked down or mid-spawn). */
static void follow_begin(uint8_t *a, int r)
{
    uint8_t *t = AT(uint8_t *, a, A_TASK);
    void *tick, *post, *dest, *cb;
    Hook *h = NULL;
    int i;
    if (!t) return;
    tick = AT(void *, t, T_TICK);
    post = AT(void *, t, T_POST_TICK);
    dest = AT(void *, t, T_DESTROY);
    cb = AT(void *, a, A_CB_ANIM_END);
    if (!idle_tick(tick) || !in_image(post) || !in_image(dest) || (cb && !in_image(cb))) return;
    for (i = 0; i < MAX_HOOK && !h; i++) if (!s_hook[i].actor) h = &s_hook[i];
    for (i = 0; i < MAX_HOOK && !h; i++) if (s_hook[i].orphan) { h = &s_hook[i]; memset(h, 0, sizeof *h); }
    if (!h) return;
    h->actor = a;
    h->task = t;
    h->record = (int16_t)r;
    h->origTick = tick;
    h->origPost = post;
    h->origDestroy = (DestroyFn)dest;
    h->origAnimEnd = cb;
    h->fromX = AT(int32_t, a, A_X);
    h->fromY = AT(int32_t, a, A_Y);
    h->blend = BLEND_TICKS;
    AT(void *, t, T_TICK) = (void *)bs_tick;
    AT(void *, t, T_POST_TICK) = (void *)bs_posttick;
    AT(void *, t, T_DESTROY) = (void *)bs_destroy;
    AT(void *, a, A_CB_ANIM_END) = cb ? (void *)bs_noop : NULL;   /* a streamed clip ending runs nothing local */
    memset(a + A_VEL, 0, 12);
    s_follows++;
    mp_log("barnsync: barn monster %d (char %u) follows the host", r, AT(uint32_t, a, A_CHAR));
}

/* Give the actor back to the local game. With a foreign post-tick over ours (companions.c suspended it
 * and holds our pointers as its originals) nothing is touched; it is retried every frame. */
static void follow_end(Hook *h, const char *why)
{
    uint8_t *t = h->task, *a = h->actor;
    if (h->orphan) return;
    if (!t || AT(void *, t, T_POST_TICK) != (void *)bs_posttick || AT(void *, t, T_DESTROY) != (void *)bs_destroy) {
        if (!h->detaching) mp_log("barnsync: barn monster %d back to this PC (%s), once its other hooks are gone", h->record, why);
        h->detaching = 1;
        return;
    }
    if (AT(void *, t, T_TICK) == (void *)bs_tick) AT(void *, t, T_TICK) = h->origTick;   /* else the game set its own (hit, carry) */
    AT(void *, t, T_POST_TICK) = h->origPost;
    AT(void *, t, T_DESTROY) = (void *)h->origDestroy;
    if (AT(void *, a, A_CB_ANIM_END) == (void *)bs_noop) AT(void *, a, A_CB_ANIM_END) = h->origAnimEnd;
    memset(a + A_VEL, 0, 12);
    if (!h->detaching) mp_log("barnsync: barn monster %d back to this PC (%s)", h->record, why);
    release_clips(h);
    memset(h, 0, sizeof *h);
}

static void orphan_all(void)
{
    int i;
    for (i = 0; i < MAX_HOOK; i++) if (s_hook[i].actor) s_hook[i].orphan = 1;   /* bs_destroy still chains */
}

/* this player is busy with actor a: the interaction candidate while the player is out of its roaming tick */
static int interacting(const uint8_t *a)
{
    uint8_t *me = party()[0], *inner, *t;
    void *tick;
    if (!me || !(inner = AT(uint8_t *, me, A_INNER)) || AT(uint8_t *, inner, IN_CANDIDATE) != a) return 0;
    if (!(t = AT(uint8_t *, me, A_TASK))) return 0;
    tick = AT(void *, t, T_TICK);
    return tick != RF4(BS_RVA_Player_TickIdle) && tick != RF4(BS_RVA_Player_TickMounted);
}

/* ---------------------------------------------------------------- guest tick */

static void guest_tick(void)
{
    uint8_t *m = mng(), *live[BARN_MAX];
    int j, i, nlive = 0, fresh, scene;
    if (m != s_mng) { orphan_all(); s_mng = m; }   /* a new manager: the old actors are gone or going */
    if (!m) return;
    advance_clock();
    fresh = stream_fresh();
    scene = mp_local_scene(1);
    if (scene) s_scenePassUntil = s_tick + PASS_LINGER;
    for (j = 0; j < BARN_MAX; j++) {
        int r = -1, want;
        uint8_t *a = slot_actor(m, j, &r);
        Hook *h;
        BarnState s;
        float at;
        if (!a) continue;
        live[nlive++] = a;
        h = hook_of(a);
        if (h && h->orphan) { memset(h, 0, sizeof *h); h = NULL; }   /* a stale orphan with the same address */
        if (interacting(a)) s_passUntil[r] = s_tick + PASS_LINGER;
        want = fresh && s_tick - s_recSeen[r] < REC_STALE
            && !(AT(uint32_t, a, A_STATUS) & (SF_PARTY | SF_RIDING | SF_RIDDEN))
            && (int32_t)(s_tick - s_scenePassUntil) >= 0 && (int32_t)(s_tick - s_passUntil[r]) >= 0
            && sample(r, &s, &at) && s.char_id == (uint16_t)AT(uint32_t, a, A_CHAR);
        if (!h) { if (want) follow_begin(a, r); continue; }
        if (h->detaching) { follow_end(h, "retry"); continue; }
        /* foreign post-tick over ours (companions.c suspension): leave it alone until ours is back */
        if (AT(void *, h->task, T_POST_TICK) != (void *)bs_posttick) continue;
        if (AT(void *, h->task, T_TICK) != (void *)bs_tick) { follow_end(h, "the game took it (hit, carried)"); continue; }
        if (!want) follow_end(h, !fresh ? "no stream" : "local interaction or party");
    }
    /* followed actors that left the barn list but live on (not destroyed: bs_destroy drops the entry) */
    for (i = 0; i < MAX_HOOK; i++) {
        Hook *h = &s_hook[i];
        int in = 0;
        if (!h->actor || h->orphan) continue;
        for (j = 0; j < nlive; j++) if (live[j] == h->actor) in = 1;
        if (!in) follow_end(h, "left the barn list");
    }
}

static void release_all(const char *why)
{
    int i;
    for (i = 0; i < MAX_HOOK; i++) if (s_hook[i].actor && !s_hook[i].orphan) follow_end(&s_hook[i], why);
}

/* ---------------------------------------------------------------- host tick */

static void host_send(void)
{
    uint8_t buf[sizeof(BarnMsgHdr) + BARN_MAX * sizeof(BarnState)], *m = mng();
    BarnMsgHdr *hd = (BarnMsgHdr *)buf;
    BarnState *st = (BarnState *)(buf + sizeof *hd);
    int j, n = 0;
    if (!m) return;
    for (j = 0; j < BARN_MAX; j++) {
        int r = -1;
        uint8_t *a = slot_actor(m, j, &r), *node, *model;
        BarnState *o;
        float rt;
        if (!a) continue;
        if (AT(uint32_t, a, A_STATUS) & (SF_PARTY | SF_RIDING | SF_RIDDEN)) continue;   /* a companion / mount: companions.c's */
        node = AT(uint8_t *, a, A_NODE);
        if (!node || (AT(uint32_t, node, N_FLAGS) & 1)) continue;   /* hidden here (companions.c suspension): not streamed */
        o = &st[n++];
        memset(o, 0, sizeof *o);
        o->record = (uint8_t)r;
        o->char_id = (uint16_t)AT(uint32_t, a, A_CHAR);
        o->x = AT(int32_t, a, A_X);
        o->y = AT(int32_t, a, A_Y);
        o->z = AT(int32_t, a, A_Z);
        o->facing = AT(uint16_t, a, A_FACING);
        o->model_yaw = AT(uint16_t, a, A_MODEL_YAW);
        o->anim = (uint16_t)AT(uint32_t, a, A_ANIM_ID);
        if ((model = AT(uint8_t *, a, A_MODEL)) != NULL) {
            if (AT(uint32_t, model, N_FLAGS) & M_FLAG_LOOP) o->flags |= BSF_LOOP;
            o->anim_time = AT(float, model, M_TIME);
            rt = AT(float, model, M_RATE) * 256.0f;
            o->rate_q8 = (int16_t)(rt > 32767 ? 32767 : rt < -32768 ? -32768 : rt);
        }
    }
    memset(hd, 0, sizeof *hd);
    hd->type = M_BARN;
    hd->version = BARN_VER;
    hd->from = (uint8_t)mp_player_index();
    hd->count = (uint8_t)n;
    hd->room = room_id();
    hd->place = monsters_place_key();
    hd->tick = mp_tick();
    mp_monster_send(0, buf, (int)sizeof *hd + n * (int)sizeof(BarnState));   /* to the guests on this room */
}

/* ---------------------------------------------------------------- API */

int barnsync_install(void)
{
    IMAGE_NT_HEADERS *nt;
    const char *off = getenv("RF4MP_NO_BARNSYNC");
    int i;
    s_ok = 0;
    if (off && *off && *off != '0') { mp_log("barnsync: off (RF4MP_NO_BARNSYNC)"); return 0; }
    for (i = 0; i < (int)(sizeof s_sig / sizeof s_sig[0]); i++)
        if (memcmp(RF4(s_sig[i].rva), s_sig[i].b, s_sig[i].n)) {
            mp_log("barnsync: %s at +%X has unexpected bytes; barn monsters are simulated on each PC", s_sig[i].name, s_sig[i].rva);
            return 0;
        }
    nt = (IMAGE_NT_HEADERS *)(g_base + ((IMAGE_DOS_HEADER *)g_base)->e_lfanew);
    s_imgLo = g_base;
    s_imgHi = g_base + nt->OptionalHeader.SizeOfImage;
    memset(s_hook, 0, sizeof s_hook);
    stream_reset();
    ad_reset(&s_ad, INTERP_DELAY);
    s_ok = 1;
    return 1;
}

void barnsync_tick(void)
{
    s_tick++;
    if (!s_ok) return;
    if (!mp_world_ready()) {   /* title / teardown: forget the actors, touch nothing */
        orphan_all();
        s_mng = NULL;
        stream_reset();
        return;
    }
    if (!field_ok()) return;   /* an arrival rebuilds the actors: keep the state as it is */
    if (mp_player_index() == 0) {   /* the host: it owns the world, it streams */
        release_all("host");
        if (mp_is_host() && mp_map_others() > 0 && s_tick % SEND_EVERY == 0) host_send();
        return;
    }
    guest_tick();
    if (s_tick - s_logAt >= 3600 && s_follows) {
        mp_log("barnsync: %u barn monsters started following the host in the last minute", s_follows);
        s_follows = 0;
        s_logAt = s_tick;
    }
}

int barnsync_on_message(int peer, const uint8_t *msg, int len)
{
    const BarnMsgHdr *hd = (const BarnMsgHdr *)msg;
    const BarnState *st;
    int i;
    if (len < 1 || msg[0] != M_BARN) return 0;
    if (!s_ok || len < (int)sizeof *hd || hd->version != BARN_VER || peer != 0 || hd->from != 0
        || mp_player_index() == 0 || len < (int)sizeof *hd + hd->count * (int)sizeof(BarnState) || hd->count > BARN_MAX)
        return 1;
    if (!mp_world_ready() || hd->room != room_id() || hd->place != monsters_place_key()) return 1;
    if (hd->room != s_streamRoom || hd->place != s_streamPlace || (s_haveNewest && (int32_t)(hd->tick - s_newest) < -600)) {
        stream_reset();   /* another place (or the host restarted): old samples are not about these actors */
        s_streamRoom = hd->room;
        s_streamPlace = hd->place;
    }
    if (s_haveNewest && (int32_t)(hd->tick - s_newest) <= 0) return 1;   /* late or duplicate */
    s_newest = hd->tick;
    s_haveNewest = 1;
    s_lastRx = s_tick;
    st = (const BarnState *)(msg + sizeof *hd);
    for (i = 0; i < hd->count; i++) {
        int r = st[i].record, k, slot = 0;
        uint32_t oldest = 0;
        if (r >= FARM_RECORDS) continue;
        for (k = 0; k < RING; k++) {   /* the free slot, else the oldest */
            if (!s_ring[r][k].have) { slot = k; break; }
            if (k == 0 || (int32_t)(s_ring[r][k].stamp - oldest) < 0) { oldest = s_ring[r][k].stamp; slot = k; }
        }
        s_ring[r][slot].stamp = hd->tick;
        s_ring[r][slot].have = 1;
        s_ring[r][slot].s = st[i];
        s_recSeen[r] = s_tick;
    }
    return 1;
}
