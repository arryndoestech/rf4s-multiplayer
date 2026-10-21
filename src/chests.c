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
 * Crates carried by another player: picking one up (this PC's player +0x108 = a remembered crate) tells
 * the room (kind 2, the crate's flag in c[0].chr); every other PC takes its own copy of that crate out
 * of play (its tick parked, its post-tick only syncs the scene node, so nobody can pick it up there)
 * and keeps it above the carrying player's puppet. Putting it down (kind 3, with x/y) puts it back in
 * play there; breaking it sets its flag, which removes it with the puff as before. The game's own
 * carry tick (Actor_TickHeldItem_FollowOrThrowOrDrop) is not used on a puppet: its slip and busy paths
 * call Player_DecrementItemStackAfterUse on this PC's item pages. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stddef.h>
#include "patch.h"
#include "rf4s.h"

int mp_world_ready(void);
int  monsters_place_role(int *stream_from);   /* 0 off, 1 authority, 2 mirror */
uint32_t monsters_place_key(void);
void mp_monster_send(int reliable, const void *msg, int len);

#define RVA_g_mapObjTypeInitTable      0x4CF530
#define RVA_InitChest                  0x14B130   /* Actor_InitFlagGatedTreasure (type 44) */
#define RVA_InitCrate                  0x14B680   /* MapEntity_SpawnTreasure (type 53) */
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

typedef void (__fastcall *InitFn)(void *actor, void *desc);
typedef void (__fastcall *OpenFn)(void *a1, void *a2, void *target);
typedef void (__fastcall *ActorFn)(void *actor);
typedef void (__fastcall *DestroyFn)(void *actor, void *arg);

#define MAX_OBJ 96
static struct { uint8_t *actor; int16_t flag; DestroyFn orig; } s_obj[MAX_OBJ];
static int s_ok, s_tick;

#pragma pack(push, 1)
typedef struct { uint16_t chr; int16_t x, y; } MazeChest;   /* x/y in whole units (actor Q12 >> 12) */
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
static struct { uint8_t *actor; int slot; void *origTick, *origPost; int fly; int32_t fx, fy, fz, fd; } s_carry[CARRY_MAX];
static uint8_t *s_myCrate;            /* the crate this PC's player carries (told to the room) */
static int16_t  s_myCrateFlag;
static uint8_t *s_flyCrate;           /* ... and after it left the hands, until it rests (or breaks) */
static int16_t  s_flyFlag;
static int      s_flyFrames, s_flyStill;
static int32_t  s_flyLast[3];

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

static void __fastcall obj_destroy(void *actor, void *arg)
{
    int i = slot_of((uint8_t *)actor);
    DestroyFn orig = i >= 0 ? s_obj[i].orig : NULL;
    if (i >= 0) s_obj[i].actor = NULL;
    for (i = 0; i < MAZE_MAX; i++) if (s_copy[i].actor == actor) { if (!orig) orig = s_copy[i].orig; s_copy[i].actor = NULL; }
    for (i = 0; i < CARRY_MAX; i++) if (s_carry[i].actor == actor) s_carry[i].actor = NULL;
    if (s_myCrate == actor) s_myCrate = NULL;
    if (s_flyCrate == actor) s_flyCrate = NULL;
    if (orig) orig(actor, arg);
}

static void remember(uint8_t *a)
{
    uint8_t *t, *st;
    int i, f = -1;
    if (!a || AT(uint32_t, a, A_CHAR) != CHAR_TREASURE || dying(a)) return;
    st = AT(uint8_t *, a, A_STATS);
    t = AT(uint8_t *, a, 0);
    if (!st || !t || AT(int16_t, st, ST_FLAG) <= 0 || slot_of(a) >= 0) return;
    for (i = 0; i < MAX_OBJ; i++) if (!s_obj[i].actor) { f = i; break; }
    if (f < 0 || AT(void *, t, T_DESTROY) == (void *)obj_destroy) return;
    s_obj[f].actor = a;
    s_obj[f].flag = AT(int16_t, st, ST_FLAG);
    s_obj[f].orig = AT(DestroyFn, t, T_DESTROY);
    AT(void *, t, T_DESTROY) = (void *)obj_destroy;
}

static void __fastcall init_chest(void *a, void *d) { ((InitFn)RF4(RVA_InitChest))(a, d); __try { remember((uint8_t *)a); } __except (EXCEPTION_EXECUTE_HANDLER) {} }
static void __fastcall init_crate(void *a, void *d) { ((InitFn)RF4(RVA_InitCrate))(a, d); __try { remember((uint8_t *)a); } __except (EXCEPTION_EXECUTE_HANDLER) {} }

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

static uint8_t *crate_by_flag(int16_t flag)
{
    int i;
    for (i = 0; i < MAX_OBJ; i++)
        if (s_obj[i].actor && s_obj[i].flag == flag && (AT(uint32_t, s_obj[i].actor, A_STATUS) & SF_CARRY) && !dying(s_obj[i].actor))
            return s_obj[i].actor;
    return NULL;
}

static void send_carry(int kind, int16_t flag, int32_t x, int32_t y)
{
    MazeChest c;
    c.chr = (uint16_t)flag;
    c.x = (int16_t)(x >> 12);
    c.y = (int16_t)(y >> 12);
    send_chests(kind, &c, 1, 1);
}

/* kind 4, unreliable, every 2nd frame of a throw: c[0] = {flag, x, y}, c[1] = {0, z, depth} (units) */
static void send_flight(int16_t flag, const uint8_t *a)
{
    MazeChest c[2];
    c[0].chr = (uint16_t)flag;
    c[0].x = (int16_t)(AT(int32_t, a, 0x58) >> 12);
    c[0].y = (int16_t)(AT(int32_t, a, 0x5C) >> 12);
    c[1].chr = 0;
    c[1].x = (int16_t)(AT(int32_t, a, 0x50) >> 12);
    c[1].y = (int16_t)(AT(int32_t, a, 0x60) >> 12);
    send_chests(4, c, 2, 0);
}

static void carry_message(int from, int kind, const MazeChest *c)
{
    uint8_t *a;
    int slot;
    if (!c || (int16_t)c->chr <= 0 || !(a = crate_by_flag((int16_t)c->chr))) return;
    if (kind == 4) {   /* in flight: drawn where the thrower's PC has it (parked: it cannot be picked up here) */
        int i = carry_of(a);
        /* only an existing carry: the pickup (kind 2) is reliable and comes first, and a flight message
         * (unreliable) that arrives after the landing (kind 3, reliable) must not park the crate again,
         * frozen in the air for good */
        if (i < 0) return;
        s_carry[i].fly = 1;
        s_carry[i].fx = (int32_t)c[0].x << 12;
        s_carry[i].fy = (int32_t)c[0].y << 12;
        s_carry[i].fz = (int32_t)c[1].x << 12;
        s_carry[i].fd = (int32_t)c[1].y << 12;
        return;
    }
    if (kind == 2) {
        slot = puppet_slot_of_player(from);
        if (slot < 1 || !puppet_actor(slot)) return;
        carry_start(a, slot);
        mp_log("chests: player %d picked up crate (flag %d); shown above its head here", from + 1, (int16_t)c->chr);
    } else {
        carry_end(a, 1, (int32_t)c->x << 12, (int32_t)c->y << 12);
        mp_log("chests: player %d put crate (flag %d) down at %d,%d", from + 1, (int16_t)c->chr, c->x, c->y);
    }
}

/* every frame: what this PC's player carries; puppets that went away let go of their crates */
static void carry_tick(void)
{
    uint8_t *me = RF4V(uint8_t *, RVA_g_playerActor), *held = me ? AT(uint8_t *, me, A_CARRIED) : NULL;
    int i;
    if (held && held != s_myCrate && AT(uint32_t, held, A_CHAR) == CHAR_TREASURE && (AT(uint32_t, held, A_STATUS) & SF_CARRY)
        && slot_of(held) >= 0) {
        s_myCrate = held;
        s_myCrateFlag = AT(int16_t, AT(uint8_t *, held, A_STATS), ST_FLAG);
        send_carry(2, s_myCrateFlag, 0, 0);
    } else if (s_myCrate && held != s_myCrate) {
        /* out of the hands: thrown or set down; followed until it rests */
        s_flyCrate = s_myCrate;
        s_flyFlag = s_myCrateFlag;
        s_flyFrames = s_flyStill = 0;
        memset(s_flyLast, 0, sizeof s_flyLast);
        s_myCrate = NULL;
    }
    if (s_flyCrate) {
        uint8_t *a = s_flyCrate;
        if (held == a || dying(a) || flag_set(s_flyFlag)) s_flyCrate = NULL;   /* caught again / broken: its flag tells the others */
        else {
            int32_t now[3];
            now[0] = AT(int32_t, a, 0x58); now[1] = AT(int32_t, a, 0x5C); now[2] = AT(int32_t, a, 0x50);
            s_flyStill = s_flyFrames && !memcmp(now, s_flyLast, sizeof now) ? s_flyStill + 1 : 0;
            memcpy(s_flyLast, now, sizeof now);
            s_flyFrames++;
            if (s_flyStill >= 6 || s_flyFrames > 300) {   /* resting whole: put it down there for the others */
                send_carry(3, s_flyFlag, now[0], now[1]);
                s_flyCrate = NULL;
            } else if (!(s_flyFrames & 1)) send_flight(s_flyFlag, a);
        }
    }
    for (i = 0; i < CARRY_MAX; i++)
        if (s_carry[i].actor && !puppet_actor(s_carry[i].slot)) carry_end(s_carry[i].actor, 0, 0, 0);
}

static void carry_reset(void)
{
    int i;
    for (i = 0; i < CARRY_MAX; i++) if (s_carry[i].actor) carry_end(s_carry[i].actor, 0, 0, 0);
    s_myCrate = NULL;
    s_flyCrate = NULL;
}

void chests_on_message(int from, const uint8_t *msg, int len)
{
    const MsgChests *m = (const MsgChests *)msg;
    int n;
    if (!s_ok || len < (int)offsetof(MsgChests, c) || !mp_world_ready()) return;
    n = m->n > MAZE_MAX ? MAZE_MAX : m->n;
    if (len < (int)(offsetof(MsgChests, c) + sizeof(MazeChest) * n)) return;
    if (m->room != RF4V(uint16_t, RVA_g_currentRoomId)) return;
    if (m->kind == 2 || m->kind == 3 || (m->kind == 4 && n >= 2)) { __try { carry_message(from, m->kind, n ? &m->c[0] : NULL); } __except (EXCEPTION_EXECUTE_HANDLER) {} return; }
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
    return ok;
}

void chests_tick(void)
{
    uint8_t *me;
    int i;
    if (!s_ok || !mp_world_ready() || !mp_others_present()) { if (s_ok) carry_reset(); return; }
    __try { carry_tick(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    if (++s_tick % 6) return;
    maze_tick();
    me = RF4V(uint8_t *, RVA_g_playerActor);
    for (i = 0; i < MAX_OBJ; i++) {
        uint8_t *a = s_obj[i].actor;
        if (!a) continue;
        if (dying(a)) continue;                                   /* its destroy wrapper forgets it */
        if (!flag_set(s_obj[i].flag)) continue;
        if (me && AT(uint8_t *, me, A_CARRIED) == a) continue;     /* carried here: this player throws it */
        carry_end(a, 0, 0, 0);                                     /* carried by a puppet: back first */
        remove_obj(a, "was opened by another player");
    }
}
