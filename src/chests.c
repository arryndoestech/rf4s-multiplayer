/* chests.c - treasure chests and breakable crates opened by another player (DESIGN.md section 5,
 * "Chests and crates").
 *
 * A map chest (MOBJ type 44, Actor_InitFlagGatedTreasure +0x14B130) and a crate (type 53,
 * MapEntity_SpawnTreasure +0x14B680) are char 143 with their MOBJ f13 (a zone-2 game flag) at stats
 * +320. Opening a chest (WorldObject_OnBreakDropLoot +0x1662C0) or breaking a thrown crate
 * (Actor_OnDefeatedCleanup +0xA8E00) drops the loot, sets that flag and destroys the object; at room
 * load an object whose flag is set is destroyed before it shows. The flags are shared (game_flags),
 * so a later visit already agrees; what was missing is the object on a PC that has it on screen when
 * the other player opens it: it stayed, and opening it again gave the loot a second time.
 *
 * - The two init slots of g_mapObjTypeInitTable (+0x4CF530, 8 B each, index = MOBJ type) are
 *   wrapped: every chest and crate that spawns is remembered with its flag (and its task's destroy
 *   pointer wrapped, so a freed actor is forgotten before its memory is reused).
 * - Every 6 frames, a remembered object whose flag is now set is removed as at room load
 *   (Task_MarkForDestruction +0xA17A0), unless this PC's player is carrying it.
 * - The interaction call (+0x1669DC in Player_TickFieldInteraction) goes through open_hook: a chest
 *   or crate whose flag is already set is removed instead of opened or picked up.
 *
 * Maze chests (maps 442..453, chars 141 Treasure Chest / 142 Pretty Chest) have no flag: a type-6 cell
 * spawns them on the place authority only (monsters.c withholds the cell contents elsewhere), into
 * the gate manager's kill list, and their loot is rolled when opened. So:
 * - the authority sends the place's chest list (char, x/y units) when it changes and every 60
 *   frames (M_CHESTS kind 0, to the players on the room);
 * - every other PC there spawns its own real chest for each one it lacks, the way the cell does
 *   (Actor_SpawnFromSpawnDescriptor +0x1E9360), and removes its copies the list no longer has; it can
 *   open them like any chest, and its loot is rolled here, as the game does for the opener;
 * - whoever opens one (WorldObject_OnBreakDropLoot through open_hook) tells the room (kind 1): every
 *   PC removes its chest with that char and position and remembers it as opened on this place.
 * An adopting authority sends its copies as the place's chests. Mimics (104/105) are monsters and
 * shared by monsters.c.
 *
 * Liftable map objects (DESIGN.md section 5 "Liftable map objects"): every object with the carriable
 * status bit 0x2000000 that a map spawns: crates (type 53, MapEntity_SpawnTreasure; f9 = 1 adds status
 * 0x1000000, the "f9 crates", 30 of them, none with a flag) and the theatre tables and chairs (types
 * 64..66, MapEntity_InitFlagGatedTreasure +0x1512B0, chars 1064..1066, 17 in MAP_DUNG_C02, no flag).
 * WorldObject_OnBreakDropLoot lifts them (E8 Player_PickUpOrCarry at +0x1663FB); a thrown or dropped
 * one always breaks where it lands (Projectile_TickPhysicsAndLanding: impact puff, Actor_OnLanded:
 * Actor_TickKnockdownRecover -> Actor_OnDefeatedCleanup; an f9 crate Actor_TickWaterFloatingState, no loot).
 * Each is known on every PC by room, place and key {char, spawn x, spawn y} (the same map record):
 * - the lift goes through the host (lift_hook on +0x1663FB): first claim wins (lift_logic.h), a guest's
 *   press only sends kind 5, the host answers kind 6, and the guest lifts from its tick under the
 *   game's gates; refused: "Someone else is carrying that";
 * - the carrier tells the room (kind 2, the key) at once and every LF_REFRESH while it carries (late
 *   joiners, and the host's hold); every other PC takes its own copy out of play (its tick parked,
 *   its post-tick only syncs the scene node, so nobody can pick it up there) and draws it in the
 *   carrying player's puppet's hands; in flight (kind 4) where the thrower's PC has it;
 * - it breaks (destroyed after the carry: kind 7) or rests whole (kind 3, with x/y): every PC removes
 *   its copy with the puff or puts it there; a flagged crate's flag removes it as before; each PC
 *   remembers the objects gone on its place this visit and the place authority repeats the list (kind
 *   8), so a player who arrives later (and spawns them again) removes them too;
 * - a carrier that goes away: its object goes back where it stood before the lift, on every other PC.
 * The game's own carry tick (Actor_TickHeldItem_FollowOrThrowOrDrop) is not used on a puppet: its slip
 * and busy paths call Player_DecrementItemStackAfterUse on this PC's item pages.
 *
 * A crate hit by a weapon (DESIGN.md section 5 "Crates broken by a hit"): Combat_ResolveHit +0xA2A50 gives
 * it an upward speed and Actor_OnHitDispatchKnockbackOrDefeat +0xA7530 its hop tick
 * (Actor_TickKnockedIntoAirAndLand +0xA77C0: the landing puff and break sound, Actor_OnLanded), then
 * Actor_TickKnockdownRecover +0xA7BF0 -> Actor_OnDefeatedCleanup +0xA8E00 drops its loot, sets its flag and
 * destroys it - all on the hitter's PC only. That PC sees its own crate's tick turn to the hop and sends the
 * launch state (kind 10); every other PC on the room runs the same game path on its copy with those
 * values, its loot slots and flag cleared first (the hitter's PC rolled the loot and sets the flag), and
 * leaves it to its own landing: the flag and gone removal wait for that (LF_HOP_HOLD frames at most).
 * Once its crate breaks, the hitter's PC says so (kind 7), so a flagless crate is gone for the others too. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stddef.h>
#include "patch.h"
#include "rf4s.h"
#include "hud.h"
#include "lift_logic.h"
#include "rewardbox_logic.h"
#include "netguard.h"   /* secgame: checks on received values (DESIGN.md section 21.2) */

int mp_world_ready(void);
int mp_player_index(void);
int  monsters_place_role(int *stream_from);   /* 0 off, 1 authority, 2 mirror */
uint32_t monsters_place_key(void);
void mp_monster_send(int reliable, const void *msg, int len);

#define RVA_g_mapObjTypeInitTable      0x4CF530
#define RVA_InitChest                  0x14B130   /* Actor_InitFlagGatedTreasure (type 44) */
#define RVA_InitCrate                  0x14B680   /* MapEntity_SpawnTreasure (type 53) */
#define RVA_InitTheatre                0x1512B0   /* MapEntity_InitFlagGatedTreasure (types 64..66: theatre tables, chair) */
#define RVA_LiftSite                   0x1663FB   /* E8 Player_PickUpOrCarry in WorldObject_OnBreakDropLoot (status 0x1000000 / 0x2000000) */
#define RVA_Player_PickUpOrCarry       0x1720E0   /* (player, target) */
#define RVA_Npc_IsBusyOrInaccessible   0xA6AB0    /* (actor) -> bool */
#define RVA_Player_TickIdle            0x1701A0   /* player ticks WorldObject_OnBreakDropLoot lifts from (compared) */
#define RVA_Player_TickMovementStep    0x171010
#define RVA_Player_TickMounted         0x1796B0
#define RVA_WorldObject_OnBreakDropLoot 0x1662C0  /* (player actor, ?, target) */
#define SITE_OPEN                      0x1669DC   /* Player_TickFieldInteraction: call WorldObject_OnBreakDropLoot */
#define RVA_Task_MarkForDestruction    0xA17A0    /* (actor) */
#define RVA_PendingDestroyTick         0xA1850    /* a task's tick once it is marked for destruction */
#define RVA_g_playerActor              0xE15078
#define RVA_g_gameFlagsBuffer_ch       0xE9E4B0   /* -> {u32 zone2_base, u32 zone2_bits, u8 *bits} */

#define AT(T, p, off) (*(T *)((uint8_t *)(p) + (off)))
#define A_CHAR      0x008
#define A_STATUS    0x010
#define A_STATS     0x130
#define A_CARRIED   0x108      /* player: the entity it carries */
#define ST_FLAG     320        /* i16: MOBJ f13 */
#define T_TICK      0x38
#define T_DESTROY   0x50
#define CHAR_TREASURE 143
#define SF_CARRY    0x2000000  /* a crate (carry / throw object) */
#define SF_F9CRATE  0x1000000  /* a crate with MOBJ f9 = 1: lifting it plays SFX_CHEST and sets +568 0x80000 */
#define SF_AIRBORNE 0x4000     /* player status: in the air (no lift) */
#define A_FLAGS568  568
#define A_INNER     0x1A8
#define IN_FLAGS16  16         /* ActorInner u32: 0x200 = the field interaction may run */
#define IN_COOLDOWN 1859       /* u8 interaction cooldown */
#define ST_HELD     178        /* stats u16: carried item id (1108 = a non-item object) */
#define LIFT_RANGE  (48 << 12)
#define LIFT_GRANT_WAIT 30     /* frames a granted lift may wait for the player to be free */
#define LIFT_REPLY_WAIT 300    /* frames a claim waits for the host */
#define GSF_NO_WORLD 0x401000u
#define RVA_g_activeKillAggregateList 0xE9ABE8   /* -> gate_mng work: +0x10 = 10 x Actor_t* kill list */
#define RVA_Actor_SyncSceneNode 0xA0F60   /* Actor_SyncSceneNodeTransformAndAnim (actor) */
#define T_POST      0x40
#define RVA_Actor_SpawnFromSpawnDescriptor 0x1E9360   /* (desc {parent, 0, u16 char, u8 1, u16 x, u16 y}) -> actor */
#define GM_KILL     0x10
#define M_CHESTS    30
#define RVA_Action_TriggerAttacker 0xB55B0   /* (task, kind, payload[112]) */
#define RVA_Sfx_PlayAtWorldPos     0xA4770   /* (id, x_q12, y_q12, volume) */
#define ACT_PUFF    0x26                     /* the open / break puff (WorldObject_OnBreakDropLoot, the crate's landing) */
#define SFX_CHEST   0x10000E7
#define SFX_CRATE   0x10000D2
#define MAZE_MAX    16
#define RVA_Actor_OnHitDispatchKnockbackOrDefeat 0xA7530   /* (actor): hop tick (Actor_OnHitReceived's launched-actor path) */
#define RVA_Actor_TickKnockedIntoAirAndLand 0xA77C0        /* the hop: gravity, landing puff 0x26 / 0xF + 0x10000D2, Actor_OnLanded */
#define RVA_Actor_TickKnockdownRecover 0xA7BF0             /* after the landing: status 0x2000000 -> Actor_OnDefeatedCleanup */
#define RVA_Actor_TickWaterFloatingState 0x14BF20          /* f9 crate after the landing: destroyed 10 frames later */
#define RVA_RestTick                0x19530                /* guard_check_icall_nop: a resting crate's task tick (MapEntity_TickTreasure) */
#define ST_LOOT     288        /* stats u32 x 4: the crate's rolled items (MapEntity_SpawnTreasure; Actor_OnDefeatedCleanup drops them) */
#define HIT_MAX     8

typedef void (__fastcall *InitFn)(void *actor, void *desc);
typedef void (__fastcall *OpenFn)(void *a1, void *a2, void *target);
typedef void (__fastcall *ActorFn)(void *actor);
typedef void (__fastcall *DestroyFn)(void *actor, void *arg);

#define MAX_OBJ 96
/* lift: a carriable (status 0x2000000) with its key; flag -1 = none */
static struct { uint8_t *actor; int16_t flag; DestroyFn orig; uint8_t lift; LiftKey k; } s_obj[MAX_OBJ];
static int s_ok, s_tick, s_liftOk;

#pragma pack(push, 1)
typedef LiftRec MazeChest;   /* {u16 chr, i16 x, i16 y}: x/y in whole units (actor Q12 >> 12) */
typedef struct { uint8_t type, kind, from, n; uint16_t room, pad; uint32_t place; MazeChest c[MAZE_MAX]; } MsgChests;
#pragma pack(pop)
/* this place's maze chests: our copies (actor + destroy wrapper), the last list, the opened ones */
static struct { uint8_t *actor; MazeChest c; DestroyFn orig; } s_copy[MAZE_MAX];
static MazeChest s_list[MAZE_MAX], s_opened[MAZE_MAX], s_sent[MAZE_MAX];
static int       s_listN, s_openedN, s_sentN, s_listFrom = -1;
static DWORD     s_listAt;
static uint32_t  s_place;
static int       s_sentTick;
static void maze_opened_here(const MazeChest *c);
void *puppet_actor(int peer);
int   puppet_slot_of_player(int player);
/* crates another player carries here; this PC's own carried crate */
#define CARRY_MAX 4
static struct { uint8_t *actor; int slot; void *origTick, *origPost; int fly; int32_t fx, fy, fz, fd, ox, oy; } s_carry[CARRY_MAX];
static uint8_t *s_myCrate;            /* the object this PC's player carries (told to the room) */
static LiftKey  s_myKey;
static DWORD    s_myAt;               /* when "I carry it" last went out */
static uint16_t s_myRoom;             /* the room it was lifted in */
static uint8_t *s_flyCrate;           /* ... and after it left the hands, until it rests (or breaks) */
static LiftKey  s_flyKey;
static int16_t  s_flyFlag;
static int      s_flyFrames, s_flyStill;
static int32_t  s_flyLast[3];
static LiftHold s_hold[LF_HOLDS];     /* host: who holds which object */
static LiftGone s_gone;               /* the objects gone on this PC's place this visit */
static DWORD    s_goneSentAt;
static struct { int active, granted; uint8_t *actor; LiftKey k; uint16_t room; int sentAt, grantedAt; } s_claim;   /* guest */
/* crates knocked by a hit: copies hopping here for another player's hit; this PC's own, followed to the break */
static struct { uint8_t *actor; int start, gone, expired; } s_hop[HIT_MAX];   /* freed when the copy is destroyed */
static struct { int used; uint8_t *actor; LiftKey k; uint16_t room; uint32_t place; int16_t flag; uint8_t landed; } s_hit[HIT_MAX];
/* the launch state of kind 10 (lf_hop_pack order): x, y, depth, z, speeds x / y / z, knockback speed and
 * angle (Combat_ResolveHit +148 / +168), facing +156/+158, hit stop +48/+50, knock frames +576 */
static const struct { uint16_t off, size; } s_hopField[LF_HOP_N] = {
    { 0x58, 4 }, { 0x5C, 4 }, { 0x60, 4 }, { 0x50, 4 }, { 112, 4 }, { 116, 4 }, { 120, 4 },
    { 148, 4 }, { 168, 2 }, { 156, 4 }, { 48, 4 }, { 576, 2 } };

static int flag_set(int id)
{
    uint8_t *gb = RF4V(uint8_t *, RVA_g_gameFlagsBuffer_ch), *bits;
    uint32_t b;
    if (id < 0 || !gb || (RF4V(uint32_t, RVA_g_globalGameStateFlags) & GSF_NO_WORLD)) return 0;
    bits = *(uint8_t **)(gb + 8);
    if (!bits) return 0;
    b = *(uint32_t *)gb + (uint32_t)id;
    if (b >= *(uint32_t *)gb + *(uint32_t *)(gb + 4)) return 0;
    return (bits[b >> 3] >> (b & 7)) & 1;
}

static int dying(const uint8_t *a)
{
    uint8_t *t = AT(uint8_t *, a, 0);
    return !t || AT(void *, t, T_TICK) == RF4(RVA_PendingDestroyTick);
}

static int slot_of(const uint8_t *a)
{
    int i;
    for (i = 0; i < MAX_OBJ; i++) if (s_obj[i].actor == a) return i;
    return -1;
}

/* this PC's carried / thrown object went away while followed: told from the tick (kind 7 gone, or kind 3
 * back to its spawn spot when it went while still held: a room change takes it out of the carrier's world) */
static struct { int pending, held; LiftKey k; uint16_t room; } s_lost;

static void __fastcall obj_destroy(void *actor, void *arg)
{
    int i = slot_of((uint8_t *)actor);
    DestroyFn orig = i >= 0 ? s_obj[i].orig : NULL;
    if (i >= 0) s_obj[i].actor = NULL;
    for (i = 0; i < MAZE_MAX; i++) if (s_copy[i].actor == actor) { if (!orig) orig = s_copy[i].orig; s_copy[i].actor = NULL; }
    for (i = 0; i < CARRY_MAX; i++) if (s_carry[i].actor == actor) s_carry[i].actor = NULL;
    for (i = 0; i < HIT_MAX; i++) {
        if (s_hop[i].actor == actor) s_hop[i].actor = NULL;
        if (s_hit[i].used && s_hit[i].actor == actor) s_hit[i].actor = NULL;   /* hit_tick decides what it was */
    }
    if (s_myCrate == actor || s_flyCrate == actor) {
        s_lost.pending = 1;
        s_lost.held = s_myCrate == actor && RF4V(uint8_t *, RVA_g_playerActor)
                   && AT(void *, RF4V(uint8_t *, RVA_g_playerActor), A_CARRIED) == actor;   /* not thrown first */
        s_lost.k = s_myCrate == actor ? s_myKey : s_flyKey;
        s_lost.room = s_myRoom;   /* the room it was lifted in (a room change may have moved on already) */
    }
    if (s_myCrate == actor) s_myCrate = NULL;
    if (s_flyCrate == actor) s_flyCrate = NULL;
    if (s_claim.actor == actor) s_claim.actor = NULL;
    if (orig) orig(actor, arg);
}

/* a chest or crate with a flag (char 143), or (lift = 1, from the init of types 53 / 64..66) any object
 * with the carriable bit: its key is its char and spawn spot (MapObj_SetupActorByTypeId +0x147240 placed
 * it at the record's x/y before the init ran) */
static void remember(uint8_t *a, int lift)
{
    uint8_t *t, *st;
    int i, f = -1, flag;
    if (!a || dying(a)) return;
    st = AT(uint8_t *, a, A_STATS);
    t = AT(uint8_t *, a, 0);
    if (!st || !t || slot_of(a) >= 0) return;
    flag = AT(int16_t, st, ST_FLAG);
    lift = lift && (AT(uint32_t, a, A_STATUS) & SF_CARRY);
    if (!lift && (AT(uint32_t, a, A_CHAR) != CHAR_TREASURE || flag <= 0)) return;
    for (i = 0; i < MAX_OBJ; i++) if (!s_obj[i].actor) { f = i; break; }
    if (f < 0 || AT(void *, t, T_DESTROY) == (void *)obj_destroy) return;
    s_obj[f].actor = a;
    s_obj[f].flag = (int16_t)(flag > 0 ? flag : -1);
    s_obj[f].orig = AT(DestroyFn, t, T_DESTROY);
    s_obj[f].lift = (uint8_t)lift;
    s_obj[f].k.chr = (uint16_t)AT(uint32_t, a, A_CHAR);
    s_obj[f].k.sx = (int16_t)(AT(int32_t, a, 0x58) >> 12);
    s_obj[f].k.sy = (int16_t)(AT(int32_t, a, 0x5C) >> 12);
    AT(void *, t, T_DESTROY) = (void *)obj_destroy;
    /* gone on this place this visit for the players here: not again (a reload of the room spawned it anew) */
    if (lift && mp_others_present() && lf_gone_has(&s_gone, RF4V(uint16_t, RVA_g_currentRoomId), monsters_place_key(), &s_obj[f].k)) {
        mp_log("chests: object %u at %d,%d is gone on this place for the others; removed here", s_obj[f].k.chr, s_obj[f].k.sx, s_obj[f].k.sy);
        ((ActorFn)RF4(RVA_Task_MarkForDestruction))(a);
    }
}

static void __fastcall init_chest(void *a, void *d) { ((InitFn)RF4(RVA_InitChest))(a, d); __try { remember((uint8_t *)a, 0); } __except (EXCEPTION_EXECUTE_HANDLER) {} }
static void __fastcall init_crate(void *a, void *d) { ((InitFn)RF4(RVA_InitCrate))(a, d); __try { remember((uint8_t *)a, 1); } __except (EXCEPTION_EXECUTE_HANDLER) {} }
static void __fastcall init_theatre(void *a, void *d) { ((InitFn)RF4(RVA_InitTheatre))(a, d); __try { remember((uint8_t *)a, 1); } __except (EXCEPTION_EXECUTE_HANDLER) {} }

/* what the opener's game shows: the puff of WorldObject_OnBreakDropLoot (payload: x/y, depth, scale
 * 1.5 at +40) and the open or break sound, at the object */
static void break_fx(uint8_t *a, int crate)
{
    uint8_t payload[112];
    memset(payload, 0, sizeof payload);
    memcpy(payload, a + 0x58, 8);
    AT(int32_t, payload, 8) = AT(int32_t, a, 0x60);
    AT(float, payload, 40) = 1.5f;
    ((void (__fastcall *)(void *, uint32_t, void *))RF4(RVA_Action_TriggerAttacker))(RF4V(void *, RVA_g_gameMainTask), ACT_PUFF, payload);
    ((void (__fastcall *)(uint32_t, int32_t, int32_t, float))RF4(RVA_Sfx_PlayAtWorldPos))(crate ? SFX_CRATE : SFX_CHEST,
        AT(int32_t, a, 0x58), AT(int32_t, a, 0x5C), 1.0f);
}

static void remove_obj(uint8_t *a, const char *why)
{
    int f = AT(int16_t, AT(uint8_t *, a, A_STATS), ST_FLAG);
    __try { break_fx(a, (AT(uint32_t, a, A_STATUS) & SF_CARRY) != 0); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    mp_log("chests: %s (flag %d) %s; removed here", (AT(uint32_t, a, A_STATUS) & SF_CARRY) ? "crate" : "chest", f, why);
    ((ActorFn)RF4(RVA_Task_MarkForDestruction))(a);
}

/* ---------------------------------------------------------------- maze chests */

static int same(const MazeChest *a, const MazeChest *b) { return a->chr == b->chr && a->x == b->x && a->y == b->y; }
static int in_set(const MazeChest *set, int n, const MazeChest *c)
{
    int i;
    for (i = 0; i < n; i++) if (same(&set[i], c)) return 1;
    return 0;
}
static void key_of(const uint8_t *a, MazeChest *c)
{
    c->chr = (uint16_t)AT(uint32_t, a, A_CHAR);
    c->x = (int16_t)(AT(int32_t, a, 0x58) >> 12);
    c->y = (int16_t)(AT(int32_t, a, 0x5C) >> 12);
}
static int maze_chest(const uint8_t *a)
{
    uint32_t c;
    if (!a || dying(a)) return 0;
    c = AT(uint32_t, a, A_CHAR);
    return c == 141 || c == 142;
}

static void send_chests(int kind, const MazeChest *c, int n, int reliable)
{
    MsgChests m;
    memset(&m, 0, sizeof m);
    m.type = M_CHESTS; m.kind = (uint8_t)kind; m.n = (uint8_t)n;
    m.room = RF4V(uint16_t, RVA_g_currentRoomId);
    m.place = s_place;
    memcpy(m.c, c, sizeof(MazeChest) * n);
    mp_monster_send(reliable, &m, (int)(offsetof(MsgChests, c) + sizeof(MazeChest) * n));
}

static void remember_opened(const MazeChest *c)
{
    if (in_set(s_opened, s_openedN, c)) return;
    if (s_openedN < MAZE_MAX) s_opened[s_openedN++] = *c;
    else { memmove(s_opened, s_opened + 1, sizeof(MazeChest) * (MAZE_MAX - 1)); s_opened[MAZE_MAX - 1] = *c; }
}

/* remove this PC's chest of that kind at that spot: a copy, or (authority) the kill-list chest */
static void remove_maze_chest(const MazeChest *c, const char *why)
{
    uint8_t *gm = RF4V(uint8_t *, RVA_g_activeKillAggregateList);
    MazeChest k;
    int i;
    for (i = 0; i < MAZE_MAX; i++)
        if (s_copy[i].actor && same(&s_copy[i].c, c) && !dying(s_copy[i].actor)) {
            break_fx(s_copy[i].actor, 0);
            ((ActorFn)RF4(RVA_Task_MarkForDestruction))(s_copy[i].actor);
            mp_log("chests: maze chest %u at %d,%d %s; removed here", c->chr, c->x, c->y, why);
        }
    for (i = 0; gm && i < 10; i++) {
        uint8_t *a = AT(uint8_t *, gm, GM_KILL + 8 * i);
        if (!maze_chest(a)) continue;
        key_of(a, &k);
        if (same(&k, c)) {
            break_fx(a, 0);
            ((ActorFn)RF4(RVA_Task_MarkForDestruction))(a);
            mp_log("chests: maze chest %u at %d,%d %s; removed here", c->chr, c->x, c->y, why);
        }
    }
}

static void maze_opened_here(const MazeChest *c)
{
    if (!mp_others_present() || !s_place) return;
    remember_opened(c);
    send_chests(1, c, 1, 1);
    mp_log("chests: opened maze chest %u at %d,%d; told the room", c->chr, c->x, c->y);
}

static void spawn_copy(const MazeChest *c)
{
    struct { void *parent; void *zero; uint16_t chr; uint8_t one, pad; uint16_t x, y; } d;
    uint8_t *a, *t;
    int i, f = -1;
    /* secgame: the authority's list names maze chests only (maze_chest: char 141 / 142); any other char id
     * would go to Actor_SpawnFromSpawnDescriptor as it came (DESIGN.md section 21.2) */
    if (c->chr != 141 && c->chr != 142) { NG_LOG_LIMITED("chests: player %d's maze chest list names char %u; not spawned", s_listFrom + 1, c->chr); return; }
    for (i = 0; i < MAZE_MAX; i++) if (!s_copy[i].actor) { f = i; break; }
    if (f < 0) return;
    memset(&d, 0, sizeof d);
    d.parent = RF4V(void *, RVA_g_gameMainTask);
    d.chr = c->chr; d.one = 1; d.x = (uint16_t)c->x; d.y = (uint16_t)c->y;
    if (!d.parent) return;
    a = (uint8_t *)((uint8_t *(__fastcall *)(void *))RF4(RVA_Actor_SpawnFromSpawnDescriptor))(&d);
    if (!a || !(t = AT(uint8_t *, a, 0))) return;
    AT(uint16_t, a, 158) = 0;   /* as the cell does: facing */
    AT(uint16_t, a, 156) = 0;
    s_copy[f].actor = a;
    s_copy[f].c = *c;
    s_copy[f].orig = AT(DestroyFn, t, T_DESTROY);
    AT(void *, t, T_DESTROY) = (void *)obj_destroy;
    mp_log("chests: maze chest %u at %d,%d of player %d's floor spawned here", c->chr, c->x, c->y, s_listFrom + 1);
}

static void maze_reset(uint32_t place)
{
    int i;
    for (i = 0; i < MAZE_MAX; i++)   /* copies of a place left behind (the transition usually took them) */
        if (s_copy[i].actor && !dying(s_copy[i].actor)) ((ActorFn)RF4(RVA_Task_MarkForDestruction))(s_copy[i].actor);
    s_listN = s_openedN = s_sentN = 0;
    s_listFrom = -1;
    s_place = place;
}

static void maze_tick(void)
{
    uint8_t *gm = RF4V(uint8_t *, RVA_g_activeKillAggregateList);
    uint32_t place = monsters_place_key();
    int from = -1, role = monsters_place_role(&from), i, n = 0;
    MazeChest cur[MAZE_MAX];
    if ((uint16_t)(RF4V(uint16_t, RVA_g_currentRoomId) - 442) > 11 || !place) { if (s_place) maze_reset(0); return; }
    if (place != s_place) maze_reset(place);
    if (role == 1) {   /* authority: this place's chests = the kill list's and our copies */
        for (i = 0; gm && i < 10 && n < MAZE_MAX; i++) {
            uint8_t *a = AT(uint8_t *, gm, GM_KILL + 8 * i);
            if (maze_chest(a)) { key_of(a, &cur[n]); if (!in_set(s_opened, s_openedN, &cur[n])) n++; }
        }
        for (i = 0; i < MAZE_MAX && n < MAZE_MAX; i++)
            if (s_copy[i].actor && !dying(s_copy[i].actor) && !in_set(cur, n, &s_copy[i].c)) cur[n++] = s_copy[i].c;
        if (n != s_sentN || memcmp(cur, s_sent, sizeof(MazeChest) * n)) {
            memcpy(s_sent, cur, sizeof(MazeChest) * n); s_sentN = n;
            send_chests(0, cur, n, 1);
            s_sentTick = s_tick;
        } else if (s_tick - s_sentTick >= 60) {
            send_chests(0, cur, n, 0);
            s_sentTick = s_tick;
        }
        return;
    }
    s_sentN = -1;   /* a new authority term sends at once */
    if (role != 2 || s_listFrom != from || GetTickCount() - s_listAt > 3000) return;
    for (i = 0; i < s_listN; i++) {   /* spawn what the authority has and we lack */
        int j, have = 0;
        if (in_set(s_opened, s_openedN, &s_list[i])) continue;
        for (j = 0; j < MAZE_MAX; j++) have |= s_copy[j].actor && same(&s_copy[j].c, &s_list[i]);
        if (!have) spawn_copy(&s_list[i]);
    }
    for (i = 0; i < MAZE_MAX; i++)    /* remove what it no longer has */
        if (s_copy[i].actor && !dying(s_copy[i].actor) && !in_set(s_list, s_listN, &s_copy[i].c)) {
            ((ActorFn)RF4(RVA_Task_MarkForDestruction))(s_copy[i].actor);
            mp_log("chests: maze chest %u at %d,%d is gone on the authority; removed here", s_copy[i].c.chr, s_copy[i].c.x, s_copy[i].c.y);
        }
}

/* ---------------------------------------------------------------- crates another player carries */

static int16_t __fastcall crate_noop(void *a) { (void)a; return 0; }

static int carry_of(const uint8_t *a)
{
    int i;
    for (i = 0; i < CARRY_MAX; i++) if (s_carry[i].actor == a) return i;
    return -1;
}

/* The parked crate's post-tick: at the carrier, then the scene node, then the node where the game
 * draws a carried crate. CarriedItem_TickSpriteFollowCarrier (+0xEC520, the carried item's node
 * callback in the game's own carry) writes node +80/+84/+88 = the carrier's bone signal slot (actor
 * +0x250, rf3CharNodeCallBackSignalSlot): the mean of its floats +100..+108 and +52..+60, y 8 lower: the
 * hands of the carry pose above the head. The old estimate (half the puppet's height + 6 units, as
 * actor z) put the crate low, inside the character (2026-10-21); it stays for a puppet without a slot. */
static void __fastcall crate_post(void *actor)
{
    uint8_t *a = (uint8_t *)actor, *p = NULL, *slot = NULL, *node;
    int i = carry_of(a);
    if (i >= 0 && s_carry[i].fly) {   /* thrown: where the thrower's PC has it in flight */
        AT(int32_t, a, 0x58) = s_carry[i].fx;
        AT(int32_t, a, 0x5C) = s_carry[i].fy;
        AT(int32_t, a, 0x60) = s_carry[i].fd;
        AT(int32_t, a, 0x50) = s_carry[i].fz;
    } else if (i >= 0 && (p = (uint8_t *)puppet_actor(s_carry[i].slot)) != NULL) {
        AT(int32_t, a, 0x58) = AT(int32_t, p, 0x58);
        AT(int32_t, a, 0x5C) = AT(int32_t, p, 0x5C);
        AT(int32_t, a, 0x60) = AT(int32_t, p, 0x60);
        slot = AT(uint8_t *, p, 0x250);
        if (slot) AT(int32_t, a, 0x50) = 0;                     /* the game resets z when the carry starts */
        else {
            int head = AT(uint16_t, p, 0xAC) / 2 + 6;          /* units: half the puppet's height, a bit above */
            AT(int32_t, a, 0x50) = -(head << 12);
        }
    }
    ((ActorFn)RF4(RVA_Actor_SyncSceneNode))(a);
    if (slot && (node = AT(uint8_t *, a, 0x18)) != NULL) {
        AT(float, node, 80) = (AT(float, slot, 100) + AT(float, slot, 52)) * 0.5f;
        AT(float, node, 84) = (AT(float, slot, 104) + AT(float, slot, 56)) * 0.5f - 8.0f;
        AT(float, node, 88) = (AT(float, slot, 108) + AT(float, slot, 60)) * 0.5f;
    }
}

static void carry_start(uint8_t *a, int slot)
{
    uint8_t *t = AT(uint8_t *, a, 0);
    int i, f = -1;
    if (!t || carry_of(a) >= 0) return;
    for (i = 0; i < CARRY_MAX; i++) if (!s_carry[i].actor) { f = i; break; }
    if (f < 0) return;
    s_carry[f].actor = a;
    s_carry[f].slot = slot;
    s_carry[f].fly = 0;
    s_carry[f].ox = AT(int32_t, a, 0x58);   /* where it stood: back there if the carrier goes away */
    s_carry[f].oy = AT(int32_t, a, 0x5C);
    s_carry[f].origTick = AT(void *, t, T_TICK);
    s_carry[f].origPost = AT(void *, t, T_POST);
    AT(void *, t, T_TICK) = (void *)crate_noop;   /* non-NULL, or the scheduler skips pre/post too */
    AT(void *, t, T_POST) = (void *)crate_post;
}

/* back in play; put = set it down at x/y (Q12) */
static void carry_end(uint8_t *a, int put, int32_t x, int32_t y)
{
    int i = carry_of(a);
    uint8_t *t;
    if (i < 0) return;
    t = AT(uint8_t *, a, 0);
    if (t && !dying(a)) {
        if (AT(void *, t, T_TICK) == (void *)crate_noop) AT(void *, t, T_TICK) = s_carry[i].origTick;
        if (AT(void *, t, T_POST) == (void *)crate_post) AT(void *, t, T_POST) = s_carry[i].origPost;
        AT(int32_t, a, 0x50) = 0;
        if (put) { AT(int32_t, a, 0x58) = x; AT(int32_t, a, 0x5C) = y; }
    }
    s_carry[i].actor = NULL;
}

static uint8_t *obj_by_key(const LiftKey *k)
{
    int i;
    for (i = 0; i < MAX_OBJ; i++)
        if (s_obj[i].actor && s_obj[i].lift && lf_key_eq(&s_obj[i].k, k) && !dying(s_obj[i].actor)) return s_obj[i].actor;
    return NULL;
}

static uint8_t *me_actor(void) { return RF4V(uint8_t *, RVA_g_playerActor); }
static uint16_t cur_room(void) { return RF4V(uint16_t, RVA_g_currentRoomId); }

/* liftable-object messages (kinds 2..9): records are {chr, x, y}; c[0] is always the key */
static void send_lift(int kind, uint16_t room, const MazeChest *c, int n, int reliable)
{
    MsgChests m;
    memset(&m, 0, sizeof m);
    m.type = M_CHESTS; m.kind = (uint8_t)kind; m.n = (uint8_t)n;
    m.from = (uint8_t)mp_player_index();
    m.room = room;
    m.place = monsters_place_key();
    memcpy(m.c, c, sizeof(MazeChest) * n);
    mp_monster_send(reliable, &m, (int)(offsetof(MsgChests, c) + sizeof(MazeChest) * n));
}

static void rec_key(MazeChest *c, const LiftKey *k) { c->chr = k->chr; c->x = k->sx; c->y = k->sy; }
static void key_rec(LiftKey *k, const MazeChest *c) { k->chr = c->chr; k->sx = c->x; k->sy = c->y; }

/* kind 2 "I carry it", kind 7 "it broke", kind 9 "my grant is unused", kind 5 "may I lift it" */
static void send_key(int kind, uint16_t room, const LiftKey *k, int reliable)
{
    MazeChest c;
    rec_key(&c, k);
    send_lift(kind, room, &c, 1, reliable);
}

/* kind 3: it rests whole at x/y (Q12) */
static void send_rest(uint16_t room, const LiftKey *k, int32_t x, int32_t y)
{
    MazeChest c[2];
    rec_key(&c[0], k);
    c[1].chr = 0; c[1].x = (int16_t)(x >> 12); c[1].y = (int16_t)(y >> 12);
    send_lift(3, room, c, 2, 1);
}

/* kind 4, unreliable, every 2nd frame of a throw: c[1] = {0, x, y}, c[2] = {0, z, depth} (units) */
static void send_flight(const LiftKey *k, const uint8_t *a)
{
    MazeChest c[3];
    rec_key(&c[0], k);
    c[1].chr = 0;
    c[1].x = (int16_t)(AT(int32_t, a, 0x58) >> 12);
    c[1].y = (int16_t)(AT(int32_t, a, 0x5C) >> 12);
    c[2].chr = 0;
    c[2].x = (int16_t)(AT(int32_t, a, 0x50) >> 12);
    c[2].y = (int16_t)(AT(int32_t, a, 0x60) >> 12);
    send_lift(4, cur_room(), c, 3, 0);
}

/* host: what this PC's own lift / carry / release means for the hold table */
static void host_note(int kind, uint16_t room, const LiftKey *k)
{
    if (!mp_is_host()) return;
    if (kind == 2) lf_refresh(s_hold, room, monsters_place_key(), k, 0, GetTickCount());
    else lf_release(s_hold, room, monsters_place_key(), k, 0);
}

/* ---------------------------------------------------------------- crates knocked by a hit */

static int hop_of(const uint8_t *a)
{
    int i;
    for (i = 0; i < HIT_MAX; i++) if (s_hop[i].actor == a) return i;
    return -1;
}

static int hit_of(const uint8_t *a)
{
    int i;
    for (i = 0; i < HIT_MAX; i++) if (s_hit[i].used && s_hit[i].actor == a) return i;
    return -1;
}

static void *tick_of(const uint8_t *a) { return AT(void *, AT(uint8_t *, a, 0), T_TICK); }

/* this PC's crate turned to the hop (a hit here): the room gets its launch state (kind 10) */
static void hit_start(int i, uint8_t *a)
{
    MazeChest c[1 + LF_HOP_N];
    int32_t v[LF_HOP_N];
    int j, f = -1, n;
    for (j = 0; j < HIT_MAX; j++) if (!s_hit[j].used) { f = j; break; }
    if (f < 0) return;
    for (j = 0; j < LF_HOP_N; j++)
        v[j] = s_hopField[j].size == 2 ? (int32_t)AT(uint16_t, a, s_hopField[j].off) : AT(int32_t, a, s_hopField[j].off);
    s_hit[f].used = 1;
    s_hit[f].actor = a;
    s_hit[f].k = s_obj[i].k;
    s_hit[f].room = cur_room();
    s_hit[f].place = monsters_place_key();
    s_hit[f].flag = s_obj[i].flag;
    s_hit[f].landed = 0;
    n = lf_hop_pack(c, &s_obj[i].k, v);
    send_lift(10, s_hit[f].room, c, n, 1);
    mp_log("chests: object %u (spawn %d,%d) knocked into the air here; the room hops it too", s_obj[i].k.chr, s_obj[i].k.sx, s_obj[i].k.sy);
}

/* another player's crate hop (kind 10): the game's own hop on this PC's copy, at rest here, with the
 * hitter's launch state. Its loot slots and flag are cleared first, so its Actor_OnDefeatedCleanup at the
 * landing drops nothing and sets nothing (the hitter's PC drops the loot through the shared drop site
 * +0xA96FF and sets the flag). */
static void hop_start(uint8_t *a, const MazeChest *c, int n, int from)
{
    LiftKey k;
    int32_t v[LF_HOP_N];
    uint8_t *st = AT(uint8_t *, a, A_STATS);
    int i, f = -1;
    if (!lf_hop_unpack(c, n, &k, v) || !st || dying(a) || carry_of(a) >= 0 || hop_of(a) >= 0 || hit_of(a) >= 0) return;
    if (tick_of(a) != RF4(RVA_RestTick)) return;   /* not at rest here (knocked here as well, or carried) */
    if (!(AT(uint32_t, a, A_STATUS) & SF_CARRY) || (AT(uint32_t, a, A_STATUS) & 0x10000)) return;
    for (i = 0; i < HIT_MAX; i++) if (!s_hop[i].actor) { f = i; break; }
    if (f < 0) return;
    for (i = 0; i < 4; i++) AT(uint32_t, st, ST_LOOT + 4 * i) = 0;
    AT(int16_t, st, ST_FLAG) = 0;
    for (i = 0; i < LF_HOP_N; i++) {
        if (s_hopField[i].size == 2) AT(uint16_t, a, s_hopField[i].off) = (uint16_t)v[i];
        else AT(int32_t, a, s_hopField[i].off) = v[i];
    }
    if (!AT(int32_t, a, 0x50)) AT(int32_t, a, 0x50) = -1;   /* off the ground, as Combat_ResolveHit */
    s_hop[f].actor = a;
    s_hop[f].start = s_tick;
    s_hop[f].gone = 0;
    s_hop[f].expired = 0;
    ((ActorFn)RF4(RVA_Actor_OnHitDispatchKnockbackOrDefeat))(a);
    mp_log("chests: player %d knocked object %u (spawn %d,%d) into the air; it hops here too", from + 1, k.chr, k.sx, k.sy);
}

/* every frame: this PC's crates that a hit here knocked into the air, followed to the break; new ones */
static void hit_tick(void)
{
    uint8_t *me = me_actor(), *held = me ? AT(uint8_t *, me, A_CARRIED) : NULL;
    int i;
    for (i = 0; i < HIT_MAX; i++) {
        uint8_t *a = s_hit[i].actor;
        int same;
        if (!s_hit[i].used) continue;
        if (a && !dying(a)) {
            void *tk = tick_of(a);
            if (tk == RF4(RVA_Actor_TickKnockdownRecover) || tk == RF4(RVA_Actor_TickWaterFloatingState)) s_hit[i].landed = 1;
            continue;
        }
        same = cur_room() == s_hit[i].room && monsters_place_key() == s_hit[i].place;
        if (lf_hit_broke(s_hit[i].flag, s_hit[i].flag > 0 && flag_set(s_hit[i].flag), s_hit[i].landed, same)) {
            send_key(7, s_hit[i].room, &s_hit[i].k, 1);
            lf_gone_add(&s_gone, s_hit[i].room, s_hit[i].place, &s_hit[i].k);
            mp_log("chests: object %u (spawn %d,%d) broke after the hit here; told the room", s_hit[i].k.chr, s_hit[i].k.sx, s_hit[i].k.sy);
        }
        s_hit[i].used = 0;
    }
    for (i = 0; i < MAX_OBJ; i++) {
        uint8_t *a = s_obj[i].actor;
        if (!a || !s_obj[i].lift || dying(a) || a == held || a == s_myCrate || a == s_flyCrate
            || carry_of(a) >= 0 || hop_of(a) >= 0 || hit_of(a) >= 0) continue;
        if (tick_of(a) == RF4(RVA_Actor_TickKnockedIntoAirAndLand)) hit_start(i, a);
    }
}

/* every 6 frames: a copy whose hop ran too long goes the old way (flag below, or gone: removed now); its
 * entry stays until it is destroyed, so hit_tick never takes it for a knock of this PC's own */
static void hop_expire(void)
{
    int i;
    for (i = 0; i < HIT_MAX; i++) {
        uint8_t *a = s_hop[i].actor;
        if (!a || s_hop[i].expired || lf_hop_holds(s_hop[i].start, s_tick)) continue;
        s_hop[i].expired = 1;
        if (s_hop[i].gone && !dying(a)) remove_obj(a, "did not land after another player's hit");
    }
}

/* gone on this place: remembered (a later visitor of this place removes it too) and removed here */
static void gone_here(const LiftKey *k, int fx, const char *why)
{
    uint8_t *a, *me = me_actor();
    int h;
    lf_gone_add(&s_gone, cur_room(), monsters_place_key(), k);
    if (!(a = obj_by_key(k)) || (me && AT(uint8_t *, me, A_CARRIED) == a)) return;
    if ((h = hop_of(a)) >= 0 && !s_hop[h].expired) {   /* hopping here: it breaks where it lands */
        s_hop[h].gone = 1;
        return;
    }
    carry_end(a, 0, 0, 0);
    if (fx) remove_obj(a, why);
    else {
        mp_log("chests: object %u at %d,%d %s; removed here", k->chr, k->sx, k->sy, why);
        ((ActorFn)RF4(RVA_Task_MarkForDestruction))(a);
    }
}

static void carry_message(int from, int kind, const MazeChest *c, int n)
{
    uint8_t *a, *me = me_actor();
    LiftKey k;
    int slot;
    if (!c || n < 1) return;
    key_rec(&k, c);
    if (kind == 7) { gone_here(&k, 1, "broke on another player's game"); return; }
    if (kind == 8) {
        int i;
        for (i = 0; i < n; i++) { key_rec(&k, &c[i]); gone_here(&k, 0, "is gone on this place for the others"); }
        return;
    }
    if (!(a = obj_by_key(&k)) || (me && AT(uint8_t *, me, A_CARRIED) == a)) return;
    if (kind == 10) { hop_start(a, c, n, from); return; }
    if (kind == 4) {   /* in flight: drawn where the thrower's PC has it (parked: it cannot be picked up here) */
        int i = carry_of(a);
        /* only an existing carry: the pickup (kind 2) is reliable and comes first, and a flight message
         * (unreliable) that arrives after the landing (kind 3 / 7, reliable) must not park the object
         * again, frozen in the air for good */
        if (i < 0 || n < 3) return;
        s_carry[i].fly = 1;
        s_carry[i].fx = (int32_t)c[1].x << 12;
        s_carry[i].fy = (int32_t)c[1].y << 12;
        s_carry[i].fz = (int32_t)c[2].x << 12;
        s_carry[i].fd = (int32_t)c[2].y << 12;
        return;
    }
    if (kind == 2) {
        if (carry_of(a) >= 0) return;   /* the carrier's repeat */
        slot = puppet_slot_of_player(from);
        if (slot < 1 || !puppet_actor(slot)) return;
        carry_start(a, slot);
        mp_log("chests: player %d carries object %u (spawn %d,%d); drawn in its hands here", from + 1, k.chr, k.sx, k.sy);
    } else if (kind == 3 && n >= 2) {
        carry_end(a, 1, (int32_t)c[1].x << 12, (int32_t)c[1].y << 12);
        mp_log("chests: player %d put object %u (spawn %d,%d) down at %d,%d", from + 1, k.chr, k.sx, k.sy, c[1].x, c[1].y);
    }
}

/* host: the hold table follows every player's lift messages, on any room */
static void host_message(int from, const MsgChests *m, int n)
{
    LiftKey k;
    MazeChest r[2];
    int ok;
    if (!mp_is_host() || from < 1 || from > 3 || n < 1) return;
    key_rec(&k, &m->c[0]);
    switch (m->kind) {
    case 2:
        if (!lf_refresh(s_hold, m->room, m->place, &k, from, GetTickCount()))
            mp_log("chests: player %d lifted object %u (spawn %d,%d) that player %d holds", from + 1, k.chr, k.sx, k.sy,
                   lf_holder(s_hold, m->room, m->place, &k, GetTickCount()) + 1);
        break;
    case 3: case 7: case 9:
        lf_release(s_hold, m->room, m->place, &k, from);
        break;
    case 5:
        ok = lf_claim(s_hold, m->room, m->place, &k, from, GetTickCount());
        r[0] = m->c[0];
        r[1].chr = (uint16_t)from; r[1].x = (int16_t)(ok == 1); r[1].y = 0;
        send_lift(6, m->room, r, 2, 1);
        mp_log("chests: player %d may %slift object %u (spawn %d,%d)", from + 1, ok == 1 ? "" : "not ", k.chr, k.sx, k.sy);
        break;
    }
}

/* the press of this PC's player lifted (or would lift) a liftable object: E8 at +0x1663FB in
 * WorldObject_OnBreakDropLoot, reached only once the game's own gates passed */
static void __fastcall lift_hook(void *pl, void *target)
{
    typedef void (__fastcall *PickFn)(void *, void *);
    PickFn orig = (PickFn)RF4(RVA_Player_PickUpOrCarry);
    uint8_t *t = (uint8_t *)target;
    int i = -1, r;
    __try {
        if (s_liftOk && mp_others_present() && mp_world_ready() && pl == (void *)me_actor() && t) i = slot_of(t);
        if (i >= 0 && !s_obj[i].lift) i = -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) { i = -1; }
    if (i < 0) { orig(pl, target); return; }
    if (carry_of(t) >= 0) { hud_toast("Someone else is carrying that"); return; }
    if (mp_is_host()) {
        r = lf_claim(s_hold, cur_room(), monsters_place_key(), &s_obj[i].k, 0, GetTickCount());
        if (r != 1) { hud_toast("Someone else is carrying that"); return; }
        orig(pl, target);
        if (AT(uint8_t *, pl, A_CARRIED) != t) lf_release(s_hold, cur_room(), monsters_place_key(), &s_obj[i].k, 0);
        return;
    }
    if (s_claim.active) return;   /* one claim at a time; the press is used up */
    memset(&s_claim, 0, sizeof s_claim);
    s_claim.active = 1;
    s_claim.actor = t;
    s_claim.k = s_obj[i].k;
    s_claim.room = cur_room();
    s_claim.sentAt = s_tick;
    send_key(5, s_claim.room, &s_claim.k, 1);
}

/* guest: the host's answer */
static void grant_message(const MsgChests *m, int n)
{
    LiftKey k;
    if (n < 2 || m->c[1].chr != (uint16_t)mp_player_index() || !s_claim.active || s_claim.granted) return;
    key_rec(&k, &m->c[0]);
    if (!lf_key_eq(&k, &s_claim.k) || m->room != s_claim.room) return;
    if (m->c[1].x) { s_claim.granted = 1; s_claim.grantedAt = s_tick; }
    else { s_claim.active = 0; hud_toast("Someone else is carrying that"); }
}

/* guest: a granted lift, from the tick, under the gates WorldObject_OnBreakDropLoot checks (player tick
 * Player_TickIdle / Player_TickMovementStep / Player_TickMounted, target not busy, cooldown clear,
 * nothing held, not in the air) and while the object still rests within reach */
static void claim_tick(void)
{
    uint8_t *p = me_actor(), *a = s_claim.actor, *pt, *inner, *st;
    void *tk;
    int ok = 0;
    if (!s_claim.active) return;
    if (!s_claim.granted) {
        if (s_tick - s_claim.sentAt > LIFT_REPLY_WAIT) { s_claim.active = 0; hud_toast("No answer from the host - try again"); }
        return;
    }
    if (a && p && !dying(a) && carry_of(a) < 0 && slot_of(a) >= 0 && cur_room() == s_claim.room
        && !RF4V(void *, RVA_g_currentScene) && !(RF4V(uint32_t, RVA_g_globalGameStateFlags) & (GSF_NO_WORLD | GSF_FADE | GSF_FIELD_MENU))
        && (pt = AT(uint8_t *, p, 0)) != NULL && (inner = AT(uint8_t *, p, A_INNER)) != NULL && (st = AT(uint8_t *, p, A_STATS)) != NULL
        && !AT(uint16_t, st, ST_HELD) && !inner[IN_COOLDOWN] && !(AT(uint32_t, p, A_STATUS) & SF_AIRBORNE)) {
        int32_t dx = AT(int32_t, a, 0x58) - AT(int32_t, p, 0x58), dy = AT(int32_t, a, 0x5C) - AT(int32_t, p, 0x5C);
        tk = AT(void *, pt, T_TICK);
        ok = (tk == RF4(RVA_Player_TickIdle) || tk == RF4(RVA_Player_TickMovementStep) || tk == RF4(RVA_Player_TickMounted))
            && dx >= -LIFT_RANGE && dx <= LIFT_RANGE && dy >= -LIFT_RANGE && dy <= LIFT_RANGE
            && !((int (__fastcall *)(void *))RF4(RVA_Npc_IsBusyOrInaccessible))(a);
    }
    if (ok) {
        s_claim.active = 0;
        if (AT(uint32_t, a, A_STATUS) & SF_F9CRATE) {   /* what the game does first for an f9 crate */
            ((void (__fastcall *)(uint32_t, int32_t, int32_t, float))RF4(RVA_Sfx_PlayAtWorldPos))(SFX_CHEST,
                AT(int32_t, a, 0x58), AT(int32_t, a, 0x5C), 1.0f);
            AT(uint32_t, a, A_FLAGS568) |= 0x80000;
        }
        ((void (__fastcall *)(void *, void *))RF4(RVA_Player_PickUpOrCarry))(p, a);
        if (AT(uint8_t *, p, A_CARRIED) == a) mp_log("chests: lifted object %u (spawn %d,%d)", s_claim.k.chr, s_claim.k.sx, s_claim.k.sy);
        else send_key(9, s_claim.room, &s_claim.k, 1);
    } else if (s_tick - s_claim.grantedAt > LIFT_GRANT_WAIT) {
        s_claim.active = 0;
        send_key(9, s_claim.room, &s_claim.k, 1);
        mp_log("chests: granted lift of object %u (spawn %d,%d) not possible any more; released", s_claim.k.chr, s_claim.k.sx, s_claim.k.sy);
    }
}

/* every frame: what this PC's player carries; puppets that went away let go of their objects */
static void carry_tick(void)
{
    uint8_t *me = me_actor(), *held = me ? AT(uint8_t *, me, A_CARRIED) : NULL;
    uint16_t room = cur_room();
    int i;
    if (s_lost.pending) {   /* destroyed while followed (its destroy wrapper said so) */
        s_lost.pending = 0;
        if (s_lost.held) {   /* still in the hands: out of this world (a room change), back where it stood elsewhere */
            send_rest(s_lost.room, &s_lost.k, (int32_t)s_lost.k.sx << 12, (int32_t)s_lost.k.sy << 12);
            mp_log("chests: carried object %u (spawn %d,%d) went with a room change; back at its spot for the others", s_lost.k.chr, s_lost.k.sx, s_lost.k.sy);
        } else {
            send_key(7, s_lost.room, &s_lost.k, 1);
            if (s_lost.room == room) lf_gone_add(&s_gone, room, monsters_place_key(), &s_lost.k);
        }
        host_note(3, s_lost.room, &s_lost.k);
    }
    if (held && held != s_myCrate && (i = slot_of(held)) >= 0 && s_obj[i].lift) {
        s_myCrate = held;
        s_myKey = s_obj[i].k;
        s_myRoom = room;
        s_myAt = GetTickCount();
        send_key(2, room, &s_myKey, 1);
        host_note(2, room, &s_myKey);
    } else if (s_myCrate && held == s_myCrate) {
        if (GetTickCount() - s_myAt >= LF_REFRESH) {   /* still carrying: for late joiners and the host's hold */
            s_myAt = GetTickCount();
            send_key(2, room, &s_myKey, 1);   /* reliable: ordered with the end (kind 3 / 7), so a repeat never re-parks it */
            host_note(2, room, &s_myKey);
        }
    } else if (s_myCrate && held != s_myCrate) {
        /* out of the hands: thrown or set down; followed until it rests or breaks */
        s_flyCrate = s_myCrate;
        s_flyKey = s_myKey;
        s_flyFlag = AT(int16_t, AT(uint8_t *, s_myCrate, A_STATS), ST_FLAG);
        s_flyFrames = s_flyStill = 0;
        memset(s_flyLast, 0, sizeof s_flyLast);
        s_myCrate = NULL;
    }
    if (s_flyCrate) {
        uint8_t *a = s_flyCrate;
        if (held == a) s_flyCrate = NULL;   /* caught again: carry_tick follows it as carried */
        else if (dying(a) || (s_flyFlag > 0 && flag_set(s_flyFlag))) {   /* broke where it landed */
            send_key(7, room, &s_flyKey, 1);
            lf_gone_add(&s_gone, room, monsters_place_key(), &s_flyKey);
            host_note(7, room, &s_flyKey);
            s_flyCrate = NULL;
        } else {
            int32_t now[3];
            now[0] = AT(int32_t, a, 0x58); now[1] = AT(int32_t, a, 0x5C); now[2] = AT(int32_t, a, 0x50);
            s_flyStill = s_flyFrames && !memcmp(now, s_flyLast, sizeof now) ? s_flyStill + 1 : 0;
            memcpy(s_flyLast, now, sizeof now);
            s_flyFrames++;
            if (s_flyStill >= 6 || s_flyFrames > 300) {   /* resting whole: put it down there for the others */
                send_rest(room, &s_flyKey, now[0], now[1]);
                host_note(3, room, &s_flyKey);
                s_flyCrate = NULL;
            } else if (!(s_flyFrames & 1)) send_flight(&s_flyKey, a);
        }
    }
    for (i = 0; i < CARRY_MAX; i++)   /* the carrier went away: back where it stood before the lift */
        if (s_carry[i].actor && !puppet_actor(s_carry[i].slot)) {
            mp_log("chests: the player carrying an object is gone; it is back at its spot here");
            carry_end(s_carry[i].actor, 1, s_carry[i].ox, s_carry[i].oy);
        }
}

/* every 6 frames: the place's gone list to the room (the place authority; with no authority, everyone
 * who has one), so a player who arrives later removes what it spawned again */
static void gone_tick(void)
{
    MazeChest c[MAZE_MAX];
    int from = -1, role = monsters_place_role(&from), i, n;
    lf_gone_place(&s_gone, cur_room(), monsters_place_key());
    if (!s_gone.n || role == 2 || GetTickCount() - s_goneSentAt < 3000) return;
    s_goneSentAt = GetTickCount();
    for (i = s_gone.n > MAZE_MAX ? s_gone.n - MAZE_MAX : 0, n = 0; i < s_gone.n; i++) rec_key(&c[n++], &s_gone.k[i]);
    send_lift(8, cur_room(), c, n, 0);
}

static void carry_reset(void)
{
    int i;
    for (i = 0; i < CARRY_MAX; i++) if (s_carry[i].actor) carry_end(s_carry[i].actor, 0, 0, 0);
    s_myCrate = NULL;
    s_flyCrate = NULL;
    s_lost.pending = 0;
    memset(&s_claim, 0, sizeof s_claim);
    memset(s_hop, 0, sizeof s_hop);
    memset(s_hit, 0, sizeof s_hit);
    memset(s_hold, 0, sizeof s_hold);
    s_gone.n = 0;
}

/* ---------------------------------------------------------------- reward boxes
 * (DESIGN.md section 5 "Reward boxes"; the decisions are rewardbox_logic.h's)
 * A turned-in request (op 458), a reward scene (ops 457 / 459 / 462) or a festival prize puts a reward box
 * (char 143) at the player's feet: RewardPopup_SpawnAndMarkItemsDiscovered (+0x1ED4E0) spawns it, keeps it
 * in g_activeRewardPopupTask (+0xE9AC48) and records it in g_lastRewardPopupRecord (+0xE9AE94), which is
 * part of the shared region `requests`. The game spawns it from the record only at map entry
 * (Map_OnEnter_QueueMapEvents +0x1EE916), so a player already in the room never saw another player's box,
 * and a player who came in later saw it and could open it a second time.
 * - Every frame this PC follows the record and its own box. A copy is spawned here by the game's own
 *   function (as at map entry) when the record names a box in this PC's room and none is up here.
 * - A copy (or a box the game spawned from the record) goes when the record is cleared (opened
 *   elsewhere: the puff and the open sound) or names another box (replaced, as the game replaces its box).
 *   A box this PC's own scene put up is only removed by an "opened" message with its key (kind 14).
 * - Opening: on the host at once, unless a guest holds the open; a guest asks the host first (kind 11,
 *   answer kind 12; first claim wins, lift_logic.h's hold table) and opens from its tick once granted
 *   (released with kind 13 if it could not). The opener tells everyone (kind 14). The loot drops through
 *   the shared drop site +0x16652C (ground items), so it exists once, for whoever picks it up; the
 *   request's own completion (Quest_OnComplete, op 525) is not part of the box and ran once already. */
#define RVA_g_activeRewardPopupTask  0xE9AC48   /* Actor_t*: this PC's reward box (one at a time) */
#define RVA_g_lastRewardPopupRecord  0xE9AE94   /* 120 B record (rewardbox_logic.h), inside region `requests` */
#define RVA_RewardPopup_Spawn        0x1ED4E0   /* RewardPopup_SpawnAndMarkItemsDiscovered(record) */
#define A_ROOM          0x54                    /* u16: the actor's room (the record's +112 is the player's) */
#define ST_LOOT_BYTES   332                     /* stats u8 x 4: level | quantity << 4 of the four items */
#define RB_GRANT_WAIT   60                      /* frames a granted open may wait for the player to be free */
#define RB_OPEN_RANGE   (48 << 12)

static RbState  s_rb;
static uint8_t *s_rbBox;                        /* this PC's box as last seen */
static LiftHold s_rbHold[LF_HOLDS];             /* host: who may open which box (key: {0, x, y}, room: the box's spot) */
static struct { int active, granted; uint8_t *box; RbKey k; int sentAt, grantedAt; } s_rbClaim;   /* guest */

static uint8_t *rb_record(void) { return (uint8_t *)RF4(RVA_g_lastRewardPopupRecord); }
static uint8_t *rb_raw(void)    { return RF4V(uint8_t *, RVA_g_activeRewardPopupTask); }
static uint8_t *rb_active(void)
{
    uint8_t *a = rb_raw();
    return a && !dying(a) && AT(uint32_t, a, A_CHAR) == CHAR_TREASURE && AT(uint8_t *, a, A_STATS) ? a : NULL;
}
static uint16_t rb_my_room(void)
{
    uint8_t *p = me_actor();
    return p ? AT(uint16_t, p, A_ROOM) : 0xFFFF;
}
static void rb_lkey(LiftKey *l, const RbKey *k) { l->chr = 0; l->sx = (int16_t)k->x; l->sy = (int16_t)k->y; }

/* kinds 11..14: c[0] = {slot 0 word, x, y} of the box, c[1] = {player, answer, 0}; the room is the box's */
static void rb_send(int kind, const RbKey *k, int player, int answer)
{
    MazeChest c[2];
    c[0].chr = k->item; c[0].x = (int16_t)k->x; c[0].y = (int16_t)k->y;
    c[1].chr = (uint16_t)player; c[1].x = (int16_t)answer; c[1].y = 0;
    send_lift(kind, k->room, c, 2, 1);
}

static void rb_remove(uint8_t *a, int fx, const char *why)
{
    if (fx) __try { break_fx(a, 0); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    ((ActorFn)RF4(RVA_Task_MarkForDestruction))(a);
    if (rb_raw() == a) RF4V(uint8_t *, RVA_g_activeRewardPopupTask) = NULL;   /* as SceneEvent_TickLifecycleStateMachine does (+0x1DCE4D) */
    mp_log("chests: reward box (room %u at %u,%u, item %u) %s; removed here", s_rb.key.room, s_rb.key.x, s_rb.key.y,
           s_rb.key.item & 0x7FF, why);
    if (a == s_rbBox) { s_rbBox = NULL; rb_box_gone(&s_rb); }
}

/* a copy's items as the record has them now (op 460 AddRewardItem fills a box after it went up:
 * RewardSlot_AddToInventoryAndQueuePopup +0x1ED7C0 writes the owner's box and the record) */
static void rb_refresh(uint8_t *a, const uint8_t *rec)
{
    uint8_t *st = AT(uint8_t *, a, A_STATS);
    int i;
    for (i = 0; st && i < RB_SLOTS; i++) {
        if (AT(uint32_t, st, ST_LOOT + 4 * i) != rb_slot_item(rec, i)) AT(uint32_t, st, ST_LOOT + 4 * i) = rb_slot_item(rec, i);
        if (st[ST_LOOT_BYTES + i] != rb_slot_byte(rec, i)) st[ST_LOOT_BYTES + i] = rb_slot_byte(rec, i);
    }
}

/* a copy may appear: the player is in the field, no scene, menu or transition */
static int rb_field_ok(void)
{
    uint8_t *p = me_actor(), *task = p ? AT(uint8_t *, p, 0) : NULL, *pool = task ? AT(uint8_t *, task, 0x18) : NULL;
    return p && RF4V(void *, RVA_g_currentMapTask) && !RF4V(void *, RVA_g_currentScene)
        && !(RF4V(uint32_t, RVA_g_globalGameStateFlags) & (GSF_ARRIVING | GSF_FADE | GSF_NO_WORLD | GSF_FIELD_MENU))
        && pool && !AT(uint32_t, pool, 112) && !AT(uint32_t, pool, 116);
}

/* open box t (WorldObject_OnBreakDropLoot with the interaction call's arguments); 1 = it opened */
static int rb_do_open(void *a1, void *a2, uint8_t *t, const RbKey *k)
{
    ((OpenFn)RF4(RVA_WorldObject_OnBreakDropLoot))(a1, a2, t);
    if (!dying(t)) return 0;
    rb_done_add(&s_rb, k, GetTickCount());
    rb_send(14, k, mp_player_index(), 0);
    if (mp_is_host()) { LiftKey l; LiftHold *h; rb_lkey(&l, k); if ((h = lf_find(s_rbHold, k->room, 0, &l)) != NULL) h->used = 0; }
    mp_log("chests: opened reward box (room %u at %u,%u, item %u); told the others", k->room, k->x, k->y, k->item & 0x7FF);
    return 1;
}

/* the interaction call reached this PC's reward box: 1 = handled here (the game's call is not made) */
static int rb_press(void *a1, void *a2, uint8_t *t)
{
    RbKey rk, k;
    int valid, holder;
    LiftKey l;
    if (!t || t != s_rbBox || t != rb_active() || s_rb.kind == RB_NONE) return 0;   /* not followed (yet): as before */
    valid = rb_key_of_record(rb_record(), &rk);
    k = s_rb.key;
    switch (rb_open_mode(&s_rb, valid, &rk)) {
    case RBO_GONE:
        rb_done_add(&s_rb, &k, GetTickCount());
        rb_remove(t, 1, "was already opened by another player");
        return 1;
    case RBO_DETACHED:   /* only this PC has it: opened here, and the record (another box's) is kept */
        RF4V(uint8_t *, RVA_g_activeRewardPopupTask) = NULL;
        ((OpenFn)RF4(RVA_WorldObject_OnBreakDropLoot))(a1, a2, t);
        if (!dying(t)) RF4V(uint8_t *, RVA_g_activeRewardPopupTask) = t;   /* not opened (busy): as it was */
        else mp_log("chests: opened reward box (room %u at %u,%u) only this PC had", k.room, k.x, k.y);
        return 1;
    }
    if (mp_is_host()) {
        rb_lkey(&l, &k);
        holder = lf_holder(s_rbHold, k.room, 0, &l, GetTickCount());
        if (holder > 0) { hud_toast("Someone else is opening that"); return 1; }
        rb_do_open(a1, a2, t, &k);
        return 1;
    }
    if (s_rbClaim.active) return 1;   /* one claim at a time; the press is used up */
    memset(&s_rbClaim, 0, sizeof s_rbClaim);
    s_rbClaim.active = 1;
    s_rbClaim.box = t;
    s_rbClaim.k = k;
    s_rbClaim.sentAt = s_tick;
    rb_send(11, &k, mp_player_index(), 0);
    return 1;
}

/* guest: a granted open, from the tick, while the box is still here and within reach (the game's own
 * gates are WorldObject_OnBreakDropLoot's: the field interaction allowed, the player idle / moving /
 * mounted, the box not busy) */
static void rb_claim_tick(void)
{
    uint8_t *p = me_actor(), *a = s_rbClaim.box, *inner;
    if (!s_rbClaim.active) return;
    if (!s_rbClaim.granted) {
        if (s_tick - s_rbClaim.sentAt > LIFT_REPLY_WAIT) { s_rbClaim.active = 0; hud_toast("No answer from the host - try again"); }
        return;
    }
    if (a && a == s_rbBox && a == rb_active() && p && (inner = AT(uint8_t *, p, A_INNER)) != NULL && AT(uint8_t *, inner, 0) == p
        && !RF4V(void *, RVA_g_currentScene) && !(RF4V(uint32_t, RVA_g_globalGameStateFlags) & (GSF_NO_WORLD | GSF_FADE | GSF_FIELD_MENU))) {
        int32_t dx = AT(int32_t, a, 0x58) - AT(int32_t, p, 0x58), dy = AT(int32_t, a, 0x5C) - AT(int32_t, p, 0x5C);
        if (dx >= -RB_OPEN_RANGE && dx <= RB_OPEN_RANGE && dy >= -RB_OPEN_RANGE && dy <= RB_OPEN_RANGE
            && rb_do_open(inner, p, a, &s_rbClaim.k)) { s_rbClaim.active = 0; return; }
    }
    if (s_tick - s_rbClaim.grantedAt > RB_GRANT_WAIT || !a || a != s_rbBox) {
        s_rbClaim.active = 0;
        rb_send(13, &s_rbClaim.k, mp_player_index(), 0);
        mp_log("chests: granted open of reward box (room %u at %u,%u) not possible any more; released",
               s_rbClaim.k.room, s_rbClaim.k.x, s_rbClaim.k.y);
    }
}

/* kinds 11..14 (any room: the host decides every open) */
static void rb_message(int from, const MsgChests *m, int n)
{
    RbKey k;
    LiftKey l;
    LiftHold *h;
    uint32_t now = GetTickCount();
    int r;
    if (n < 2) return;
    k.item = m->c[0].chr; k.x = (uint16_t)m->c[0].x; k.y = (uint16_t)m->c[0].y; k.room = m->room;
    rb_lkey(&l, &k);
    switch (m->kind) {
    case 11:   /* host: may this guest open it */
        if (!mp_is_host() || from < 1 || from > 3) return;
        r = rb_done_has(&s_rb, &k, now) ? 2 : lf_claim(s_rbHold, k.room, 0, &l, from, now) == 1;
        rb_send(12, &k, from, r);
        mp_log("chests: player %d may %sopen reward box (room %u at %u,%u)%s", from + 1, r == 1 ? "" : "not ", k.room, k.x, k.y,
               r == 2 ? ": already opened" : "");
        return;
    case 12:   /* guest: the host's answer to this PC's claim */
        if (mp_is_host() || m->c[1].chr != (uint16_t)mp_player_index() || !s_rbClaim.active || s_rbClaim.granted
            || !rb_key_eq(&k, &s_rbClaim.k)) return;
        if (m->c[1].x == 1) { s_rbClaim.granted = 1; s_rbClaim.grantedAt = s_tick; return; }
        s_rbClaim.active = 0;
        if (m->c[1].x == 2) {
            rb_done_add(&s_rb, &k, now);
            if (s_rbBox && rb_opened_is_mine(&s_rb, &k) && !dying(s_rbBox)) rb_remove(s_rbBox, 1, "was already opened by another player");
        } else hud_toast("Someone else is opening that");
        return;
    case 13:   /* host: a guest's grant is unused */
        if (mp_is_host()) lf_release(s_rbHold, k.room, 0, &l, from);
        return;
    case 14:   /* someone opened it: gone everywhere */
        rb_done_add(&s_rb, &k, now);
        if (mp_is_host() && (h = lf_find(s_rbHold, k.room, 0, &l)) != NULL) h->used = 0;
        if (s_rbClaim.active && rb_key_eq(&k, &s_rbClaim.k)) s_rbClaim.active = 0;
        if (s_rbBox && rb_opened_is_mine(&s_rb, &k) && !dying(s_rbBox)) rb_remove(s_rbBox, 1, "was opened by another player");
        return;
    }
}

/* every frame while others share the world */
static void rb_tick(void)
{
    uint8_t *rec = rb_record(), *box = rb_active();
    RbKey rk, own;
    int valid = rb_key_of_record(rec, &rk), changed = rb_observe(&s_rb, valid, &rk);
    uint16_t room = rb_my_room();
    uint32_t now = GetTickCount();
    if (box != s_rbBox) {
        s_rbBox = box;
        if (box) {
            uint8_t *st = AT(uint8_t *, box, A_STATS);
            own.room = room;
            own.x = (uint16_t)(AT(int32_t, box, 0x58) >> 12);
            own.y = (uint16_t)(AT(int32_t, box, 0x5C) >> 12);
            own.item = (uint16_t)((AT(uint32_t, st, ST_LOOT) & 0x7FF) | ((st[ST_LOOT_BYTES] >> 4) << 11));
            rb_box_new(&s_rb, 0, changed, valid, &rk, room, &own);
            mp_log("chests: reward box up here (room %u at %u,%u, item %u): %s", s_rb.key.room, s_rb.key.x, s_rb.key.y,
                   s_rb.key.item & 0x7FF, s_rb.kind == RB_OWN ? "this player's" : "the shared record's");
        } else rb_box_gone(&s_rb);
    }
    if (box) {
        switch (rb_box_action(&s_rb, valid, &rk)) {
        case RBA_REMOVE:  rb_done_add(&s_rb, &s_rb.key, now); rb_remove(box, 1, "was opened by another player"); break;
        case RBA_DROP:    rb_remove(box, 0, "was replaced by another reward box"); break;
        case RBA_REFRESH: rb_refresh(box, rec); break;
        }
    }
    if (rb_may_spawn(&s_rb, valid, &rk, room, rb_raw() != NULL, rb_field_ok(), now)) {
        ((void (__fastcall *)(void *))RF4(RVA_RewardPopup_Spawn))(rec);   /* as Map_OnEnter_QueueMapEvents does */
        if ((box = rb_active()) != NULL) {
            s_rbBox = box;
            rb_box_new(&s_rb, 1, 0, valid, &rk, room, &rk);
            mp_log("chests: another player's reward box (room %u at %u,%u, item %u) spawned here", rk.room, rk.x, rk.y, rk.item & 0x7FF);
        } else s_rb.stable = 0;   /* did not spawn: wait again before the next try */
    }
    if (!mp_is_host()) rb_claim_tick();
}

static void rb_reset(void)
{
    memset(&s_rbClaim, 0, sizeof s_rbClaim);
    memset(s_rbHold, 0, sizeof s_rbHold);
    s_rbBox = NULL;
    rb_box_gone(&s_rb);
    s_rb.seen = 0;
}

/* host: a guest left the session (world_player_left): what it held is free */
void chests_player_left(int peer)
{
    int n = lf_drop_player(s_hold, peer);
    if (n) mp_log("chests: player %d left; %d held object(s) free again", peer + 1, n);
    lf_drop_player(s_rbHold, peer);   /* and the reward box it was about to open */
}

void chests_on_message(int from, const uint8_t *msg, int len)
{
    const MsgChests *m = (const MsgChests *)msg;
    int n;
    if (!s_ok || len < (int)offsetof(MsgChests, c) || !mp_world_ready()) return;
    n = m->n > MAZE_MAX ? MAZE_MAX : m->n;
    if (len < (int)(offsetof(MsgChests, c) + sizeof(MazeChest) * n)) return;
    if (m->kind >= 11 && m->kind <= 14) {   /* reward boxes */
        __try { rb_message(from, m, n); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        return;
    }
    if (m->kind >= 2 && m->kind <= 10) {
        __try {
            if (mp_is_host()) host_message(from, m, n);   /* any room: the host decides every lift */
            if (m->kind == 6 && !mp_is_host()) grant_message(m, n);
            if (m->room == cur_room() && m->place == monsters_place_key() && m->kind != 5 && m->kind != 6 && m->kind != 9)
                carry_message(from, m->kind, m->c, n);
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        return;
    }
    if (m->room != cur_room()) return;
    if (!s_place || m->place != s_place) return;
    __try {
        if (m->kind == 0) {
            memcpy(s_list, m->c, sizeof(MazeChest) * n);
            s_listN = n; s_listFrom = from; s_listAt = GetTickCount();
        } else if (m->kind == 1 && n == 1) {
            remember_opened(&m->c[0]);
            remove_maze_chest(&m->c[0], "was opened by another player");
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

/* the player interacts with a chest (open) or a crate (pick up) */
static void __fastcall open_hook(void *a1, void *a2, void *target)
{
    uint8_t *t = (uint8_t *)target, *st;
    int skip = 0;
    if (s_ok && mp_others_present() && mp_world_ready()) {   /* a reward box: shared, opened once (rb_press) */
        int handled;
        __try { handled = rb_press(a1, a2, t); }
        __except (EXCEPTION_EXECUTE_HANDLER) { handled = 1; mp_log("chests: fault while opening a reward box; the press is dropped"); }
        if (handled) return;
    }
    __try {
        if (s_ok && t && AT(uint32_t, t, A_CHAR) == CHAR_TREASURE && (st = AT(uint8_t *, t, A_STATS)) != NULL
            && AT(int16_t, st, ST_FLAG) > 0 && flag_set(AT(int16_t, st, ST_FLAG)) && !dying(t)) {
            remove_obj(t, "was already opened by another player");
            skip = 1;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { skip = 0; }
    if (!skip) {
        MazeChest mc;
        int maze = 0;
        __try {
            maze = s_ok && t && (AT(uint32_t, t, A_CHAR) == 141 || AT(uint32_t, t, A_CHAR) == 142) && !dying(t)
                && (uint16_t)(RF4V(uint16_t, RVA_g_currentRoomId) - 442) <= 11;
            if (maze) { mc.chr = (uint16_t)AT(uint32_t, t, A_CHAR); mc.x = (int16_t)(AT(int32_t, t, 0x58) >> 12); mc.y = (int16_t)(AT(int32_t, t, 0x5C) >> 12); }
        } __except (EXCEPTION_EXECUTE_HANDLER) { maze = 0; }
        ((OpenFn)RF4(RVA_WorldObject_OnBreakDropLoot))(a1, a2, target);
        __try { if (maze && dying(t)) maze_opened_here(&mc); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
}

int chests_install(void)
{
    uint64_t e1 = (uint64_t)RF4(RVA_InitChest), w1 = (uint64_t)init_chest;
    uint64_t e2 = (uint64_t)RF4(RVA_InitCrate), w2 = (uint64_t)init_crate;
    int ok = patch_bytes(RVA_g_mapObjTypeInitTable + 8 * 44, (const uint8_t *)&e1, (const uint8_t *)&w1, 8, "map object init 44 (chest)")
           & patch_bytes(RVA_g_mapObjTypeInitTable + 8 * 53, (const uint8_t *)&e2, (const uint8_t *)&w2, 8, "map object init 53 (crate)")
           & hook_call(SITE_OPEN, RVA_WorldObject_OnBreakDropLoot, (void *)open_hook);
    s_ok = ok;
    mp_log(ok ? "chests: installed" : "chests: not installed (unexpected code bytes); chests and crates are not shared live");
    if (ok) {   /* liftable objects: the theatre tables and chairs (types 64..66 share one init) and the lift */
        uint64_t e3 = (uint64_t)RF4(RVA_InitTheatre), w3 = (uint64_t)init_theatre;
        int t;
        s_liftOk = hook_call(RVA_LiftSite, RVA_Player_PickUpOrCarry, (void *)lift_hook);
        for (t = 64; t <= 66; t++)
            if (!patch_bytes(RVA_g_mapObjTypeInitTable + 8u * (uint32_t)t, (const uint8_t *)&e3, (const uint8_t *)&w3, 8, "map object init 64..66 (theatre furniture)"))
                mp_log("chests: map object type %d not wrapped; those theatre pieces are not shared while carried", t);
        if (!s_liftOk) mp_log("chests: lift site not hooked; lifting crates is not arbitrated");
    }
    return ok;
}

void chests_tick(void)
{
    uint8_t *me;
    int i, j;
    if (!s_ok || !mp_world_ready() || !mp_others_present()) { if (s_ok) { carry_reset(); rb_reset(); } return; }
    __try { carry_tick(); if (!mp_is_host()) claim_tick(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    __try { rb_tick(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    __try { hit_tick(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    if (++s_tick % 6) return;
    maze_tick();
    __try { gone_tick(); hop_expire(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    me = RF4V(uint8_t *, RVA_g_playerActor);
    for (i = 0; i < MAX_OBJ; i++) {
        uint8_t *a = s_obj[i].actor;
        if (!a) continue;
        if (dying(a)) continue;                                   /* its destroy wrapper forgets it */
        if ((j = hop_of(a)) >= 0 && !s_hop[j].expired) continue;  /* hopping for another player's hit: it breaks where it lands */
        if (!flag_set(s_obj[i].flag)) continue;
        if (me && AT(uint8_t *, me, A_CARRIED) == a) continue;     /* carried here: this player throws it */
        carry_end(a, 0, 0, 0);                                     /* carried by a puppet: back first */
        remove_obj(a, "was opened by another player");
    }
}
