/* grounditems.c - shared ground items (DESIGN.md section 5, "Ground items").
 *
 * The game's ground item is an "item" actor made by Item_SpawnVisualTask (+0xE9A20). A dropped or
 * thrown one flies with Projectile_TickPhysicsAndLanding (+0xEB040, installed by
 * Item_ApplyThrowVelocity); on landing the game snaps x/y to the tile grid, clears the thrower (+0x108)
 * and installs Actor_TickFlyingProjectile_FallAndLand (+0xEA5C0), the resting tick (expiry timer at
 * actor +580: only counts down while 10 or more ground items exist, then a sparkle and
 * Task_MarkForDestruction). The player picks one up with Player_PickUpOrCarry (+0x1720E0), called for
 * an actor target at +0x1673BB in Player_TickFieldInteraction: the item becomes the carried entity
 * (player +0x108) and equipment slot 0.
 *
 * Here:
 *   - items this player's actions put on the ground are watched until they rest, then shared:
 *     the carried item of g_playerActor[0] (thrown or put down), and what the hooked
 *     ItemDrop_SpawnInWorld (+0xE9840) call sites drop (crop harvest, tool hits on rocks / stumps /
 *     weeds, chests and breakables, a held item that no longer fits, shearing), a maze cell's floor
 *     items (spawned on the cell's authority only), boss drops (one canonical set), and, with
 *     killer_loot, ordinary shared-monster drops (rolled on the killer's PC only);
 *   - search-spot items (each PC's own, same spots) are host-arbitrated too and removed everywhere
 *     once picked up;
 *   - the host keeps the table of live shared items, relays them to the players on the same place
 *     and arbitrates every pickup (first claim wins);
 *   - copies are spawned with ItemDrop_SpawnInWorld(record, x, y, exact = 1): no position jitter, no
 *     RNG draw; the gameplay RNG and the recipe-discovered word are saved and restored around it;
 *   - copies (not the sharer's own item) never expire locally (+580 held at its full value), so
 *     expiry follows the sharer's game;
 *   - a copy that vanishes on its own (expiry, water, eaten by a barn monster) is reported and removed
 *     everywhere;
 *   - item actors are children of g_gameMainTask and outlive a map change: an item keeps its room
 *     (actor +84), Actor_RecomputePerFrameVisibilityFlags (+0x9FA70) marks it "other map" while the
 *     player is elsewhere, and it is there again on return (also after a night). So copies and the
 *     sharer's own items stay tracked per place across map changes, and the host keeps every entry
 *     until it is taken, gone or its owner leaves the session;
 *   - after every full snapshot (join, resync, the host's morning, a day change) a guest re-announces
 *     its own items and asks for the host's whole list; every tracked item not on it (copies and the
 *     guest's own items alike) is removed, so the guest's ground follows the host's world.
 * E8 drop calls are redirected; Actor_OnDefeatedCleanup is wrapped to select one shared boss-loot roll. */
#include <windows.h>
#include <string.h>
#include <stdlib.h>
#include "rf4s.h"
#include "patch.h"
#include "grounditems.h"
#include "monsters.h"
#include "options.h"
#include "hud.h"
#include "puppet.h"        /* puppet_sync_node / puppet_shadow_forget for the flight visuals */
#include "furn_logic.h"    /* furn_task_actor: the furniture walk (tests/furn_test.c) */
#include "flight_logic.h"
#include "fault.h"
#include "netguard.h"   /* secgame: checks on received values (DESIGN.md section 21.2) */

/* ---------------------------------------------------------------- RF4S.exe RVAs */
#define GI_RVA_ItemDrop_SpawnInWorld     0xE9840   /* (u16 *record, x, y, char exact) -> item task; exact: no jitter, no RNG */
#define GI_RVA_Player_PickUpOrCarry      0x1720E0  /* (player, target actor) */
#define GI_RVA_PickupSite                0x1673BB  /* E8 Player_PickUpOrCarry in Player_TickFieldInteraction (actor targets) */
#define GI_RVA_Task_MarkForDestruction   0xA17A0   /* (actor) */
#define GI_RVA_ItemDestroy               0xE9E30   /* j_Actor_DestroyAndFreeResources: an item task's +0x50 (Item_SpawnVisualTask) */
#define GI_RVA_ItemRestTick              0xEA5C0   /* Actor_TickFlyingProjectile_FallAndLand: resting on the ground (compared) */
#define GI_RVA_ItemFlightTick            0xEB040   /* Projectile_TickPhysicsAndLanding: in flight (compared) */
#define GI_RVA_PendingDestroyTick        0xA1850   /* Actor_TickPendingDestroyCountdown: marked for destruction (compared) */
#define GI_RVA_Player_TickIdle           0x1701A0  /* player states a granted pickup may start from (compared) */
#define GI_RVA_Player_TickMovementStep   0x171010
#define GI_RVA_Player_TickHoldingItem    0x1725C0
#define GI_RVA_g_mmixRandomState         0xE980A8  /* u64 gameplay LCG */
#define GI_RVA_g_itemDiscoveredBitset    0xE94110  /* u32[]: Item_SpawnVisualTask sets the bit of ids 1025..1082 */
#define GI_RVA_SearchItem_RollSpots      0x231FF0  /* SearchItem_RollSpotsAndSpawnFromArchive(mng work, spots, archive) */
#define GI_RVA_SearchSpawnSite           0x231F33  /* E8 of it in SearchItemMng_TickRollAndSpawnDailySpots */
#define GI_RVA_g_calendarDailyRandomSeed 0xE94F98  /* u32, rolled at the day change (host-only synced region) */
#define GI_RVA_Item_SpawnVisualTask      0xE9A20   /* (parent task, u16 *record) -> item task (tick Actor_ReleaseHeldEntityAsProjectile -> resting) */
#define GI_RVA_KillDropSite              0xA93E2   /* E8 ItemDrop_SpawnInWorld in Actor_OnDefeatedCleanup: the kill's drop-table roll (stats +288) */
#define GI_RVA_BossCrystalDropSite       0xA94EA   /* boss crystal ItemDrop_SpawnInWorld in Actor_OnDefeatedCleanup */
#define GI_RVA_BossOrbDropSite           0xA95DA   /* boss orb ItemDrop_SpawnInWorld in Actor_OnDefeatedCleanup */
#define GI_RVA_Actor_OnDefeatedCleanup   0xA8E00   /* (actor): drops kill loot, crystals/orbs, defeat event */
#define GI_RVA_FloorItemSite             0x17AD76  /* E8 Item_SpawnVisualTask in ProcDungeon_ScatterRandomFloorItems (maze cells) */

static const struct { uint32_t rva; uint8_t n; uint8_t b[16]; const char *name; } s_sig[] = {
    { GI_RVA_ItemDrop_SpawnInWorld,    16, {0x40,0x53,0x55,0x56,0x48,0x83,0xEC,0x30,0x41,0x0F,0xB6,0xD9,0x41,0x8B,0xF0,0x8B}, "ItemDrop_SpawnInWorld" },
    { GI_RVA_Player_PickUpOrCarry,     16, {0x48,0x89,0x5C,0x24,0x08,0x57,0x48,0x83,0xEC,0x20,0x48,0x8B,0xF9,0x48,0x8B,0xDA}, "Player_PickUpOrCarry" },
    { GI_RVA_Task_MarkForDestruction,  10, {0x48,0x85,0xC9,0x0F,0x84,0xA5,0x00,0x00,0x00,0x53}, "Task_MarkForDestruction" },
    { GI_RVA_ItemDestroy,               5, {0xE9,0x8B,0x4F,0xFB,0xFF}, "j_Actor_DestroyAndFreeResources" },
    { GI_RVA_ItemRestTick,             12, {0x40,0x53,0x48,0x81,0xEC,0xA0,0x00,0x00,0x00,0x48,0x8B,0x05}, "Actor_TickFlyingProjectile_FallAndLand" },
    { GI_RVA_ItemFlightTick,           12, {0x40,0x53,0x57,0x41,0x57,0x48,0x81,0xEC,0x90,0x01,0x00,0x00}, "Projectile_TickPhysicsAndLanding" },
    { GI_RVA_PendingDestroyTick,       10, {0x0F,0xB7,0x41,0x36,0x66,0x85,0xC0,0x74,0x08,0x66}, "Actor_TickPendingDestroyCountdown" },
    { GI_RVA_Player_TickIdle,          10, {0x48,0x89,0x5C,0x24,0x18,0x57,0x48,0x83,0xEC,0x20}, "Player_TickIdle" },
    { GI_RVA_Player_TickMovementStep,  10, {0x48,0x89,0x5C,0x24,0x10,0x48,0x89,0x6C,0x24,0x18}, "Player_TickMovementStep" },
    { GI_RVA_Player_TickHoldingItem,   10, {0x40,0x53,0x48,0x83,0xEC,0x20,0x8B,0x91,0x58,0x01}, "Player_TickHoldingItem" },
    { GI_RVA_Actor_OnDefeatedCleanup,   10, {0x40,0x55,0x53,0x48,0x8D,0x6C,0x24,0xD8,0x48,0x81}, "Actor_OnDefeatedCleanup" },
};

/* ItemDrop_SpawnInWorld call sites whose item lands because of this PC's player (E8, checked) */
static const struct { uint32_t site; const char *what; } s_dropSite[] = {
    { 0x1864B1, "crop harvest" },           { 0x1866A8, "crop harvest" },   /* Crop_BumpStatsAndRollHarvestDropAndNpcEvent */
    { 0x18AE64, "tool hit" }, { 0x18B259, "tool hit" }, { 0x18B2AA, "tool hit" }, { 0x18B449, "tool hit" },
    { 0x18B50B, "tool hit" }, { 0x18B923, "tool hit" }, { 0x18BB68, "tool hit" }, { 0x18BD68, "tool hit" },
    { 0x18BF6E, "tool hit" }, { 0x18BFC3, "tool hit" },                     /* TileObject_ApplyToolHit */
    { 0x16652C, "chest" },                  { 0x16670C, "breakable" },      /* WorldObject_OnBreakDropLoot */
    { 0xA96FF, "thrown crate" },                                            /* Actor_OnDefeatedCleanup, chars 141..143 */
    { 0x167E0F, "hand overflow" }, { 0x167E97, "hand overflow" },
    { 0x167F68, "hand overflow" }, { 0x167FAF, "hand overflow" },          /* Actor_ReconcileHeldAndEquipSlots (bag full) */
    { 0x1722AC, "hand swap" },                                              /* Player_AttachHeldItem: the old held stack */
    { 0x1E3CD6, "shearing" },               { 0x1E3F27, "shearing" },       /* Monster_ShearWoolyOnHit_111_176 */
    { 0x21B0E1, "broken furniture" },       { 0x21B16A, "broken furniture" }, /* op 590 BreakFurniture: its Lumber and Material Stone */
};

/* ---------------------------------------------------------------- offsets */
#define T_TICK          0x38
#define T_DESTROY       0x50       /* called as (actor, arg) in the destroy phase */
#define A_STATUS        0x10
#define SF_ITEM         0x10
#define SF_RIDING       0x4000
#define A_X             0x58       /* Q12 */
#define A_Y             0x5C
#define A_CARRIER       0x108      /* item: its carrier / thrower; player: the carried entity */
#define STATS_HELD      178        /* u16 carried item id */
#define INNER_COOLDOWN  1859       /* u8, interaction cooldown (Player_TickFieldInteraction) */
#define INNER_ACTION    1880       /* u32 action flags; & 0x108 = input locked */
#define A_RECORD        380        /* 28-byte Save_Item_t */
#define A_ROOM_ID       0x54       /* u16 room of an actor (Actor_AllocTask: the map's base id; Actor_RecomputePerFrameVisibilityFlags
                                      hides other rooms; a map exit moves a thrown item to its destination, flight_logic.h) */
#define A_REST_TIMER    580        /* u32 resting item's expiry timer */
#define REST_TIMER_FULL 360
#define GSF_NO_WORLD    0x401000u

/* ---------------------------------------------------------------- tuning */
#define MAX_COPIES      128
#define MAX_WATCH       32
#define MAX_ENTRIES     512
#define MAX_PENDING     64
#define SETTLE_TICKS    20         /* field ok on one place this long before anything is shared or spawned */
#define REST_TICKS      2          /* resting this many ticks: landed */
#define GONE_DELAY      10         /* a vanished copy is reported only if the field is still up this much later */
#define CLAIM_TIMEOUT   300        /* host: a grant nobody finished is freed */
#define GRANT_WAIT      30         /* guest: try the granted pickup this long */
#define REPLY_WAIT      300        /* guest: give up on an unanswered claim */
#define WATCH_TTL       900        /* a noncanonical item that never rests is forgotten */
#define PENDING_TTL     600
#define PICK_RANGE      (48 << 12)
#define ECHO_DX         (32 << 12)
#define SPAWNS_PER_TICK 4
#define PAUSE_MAX       600        /* guest: sharing pauses this long while unsynced (a resync) before it ends */
#define REMOVED_RING    512        /* host: ids taken or gone (a late re-announce of one is answered with a despawn) */

typedef void *(__fastcall *DropFn)(void *record, int x, int y, char exact);
typedef void  (__fastcall *CleanupFn)(void *actor);
typedef void *(__fastcall *VisualFn)(void *parent, void *record);
typedef void  (__fastcall *PickFn)(void *player, void *target);
typedef void  (__fastcall *ActorFn)(void *actor);
typedef void  (__fastcall *DestroyFn)(void *actor, void *arg);

#define AT(T, p, off) (*(T *)((uint8_t *)(p) + (off)))

/* room/place: where the item lies (the sharer's place when shared, the message's for a copy) */
typedef struct { uint64_t id; uint8_t *actor; uint8_t used, origin, echo, gone, goneCounts; uint16_t room; uint32_t place, goneAt, seenAt; } Copy;
typedef struct { uint8_t *actor; uint8_t used, rest, canonical; uint32_t since; } Watch;
typedef struct { uint64_t id; uint16_t room; uint32_t place; int32_t x, y; uint8_t rec[28]; int claimBy; uint32_t claimAt; uint8_t used; } Entry;
typedef struct { MsgGround m; uint32_t at; uint8_t used, echo; } Pending;

static int      s_ok;                 /* installed */
static CleanupFn s_cleanupOrig;
static int s_cleanupMode;             /* monsters.c: 0 local, 1 canonical boss roll, 2 suppress mirror copy */
static int      s_active;             /* sharing this frame */
static int      s_paused;             /* guest: unsynced for a moment; tracked items cannot be picked up */
static uint32_t s_pauseTicks;
static int      s_echo;
static int      s_me;
static uint32_t s_lastTick;           /* heartbeat: the hooks pass everything through when the tick stopped */
static uint32_t s_serial;

static uint16_t s_room;               /* this PC's place */
static uint32_t s_place;
static int      s_haveRoom, s_settle, s_settled, s_wasOut;
static int      s_enterValid;         /* guest: GI_ENTER sent for (s_enterRoom, s_enterPlace) */
static uint16_t s_enterRoom;
static uint32_t s_enterPlace;
static uint32_t s_enterAt;            /* guest: when GI_ENTER went out (copies not listed since are stale) */
static uint32_t s_enterSeq;           /* guest: serial of the last GI_ENTER (the host echoes it in the closing one) */
static int      s_enterAll;           /* guest: the last GI_ENTER asked for every place (GIE_ALL) */
static int      s_allWanted;          /* guest: a full snapshot was applied; reconcile every place */
static int      s_allPending;         /* guest: a GIE_ALL request is not answered yet (a newer GI_ENTER keeps its scope) */

static Copy     s_copy[MAX_COPIES];
static Watch    s_watch[MAX_WATCH];
static Pending  s_pend[MAX_PENDING];
static Entry    s_ent[MAX_ENTRIES];   /* host */
static int      s_pOn[4];             /* host: guest p's last GI_ENTER */
static uint16_t s_pRoom[4];
static uint32_t s_pPlace[4];
static uint64_t s_removed[REMOVED_RING];
static uint32_t s_removedPos;
/* guest: own shared items left on the ground as plain items when a long pause ended sharing with the
 * world still loaded; the host still lists them (M_LOADED keeps a guest's entries), so they are
 * reported gone when sharing resumes, or every other PC kept a copy next to this PC's plain item */
static uint64_t s_unshared[MAX_COPIES];
static int      s_unsharedN;

/* guest: one pickup at a time; spot = a search-spot item (actor = this PC's own item, map / seed / x / y
 * name the spot as in GI_SPOT) */
static struct {
    int active, granted, spot;
    uint64_t id;
    uint16_t held, map;
    uint32_t sentAt, grantedAt, seed;
    int32_t x, y;
    uint8_t *actor;
} s_claim;

static uint32_t tick(void)         { return mp_tick(); }
static uint8_t *player(void)       { return RF4V(uint8_t *, RVA_g_playerActor); }
static uint32_t gsf(void)          { return RF4V(uint32_t, RVA_g_globalGameStateFlags); }
static int      in_scene(void)     { return RF4V(void *, RVA_g_currentScene) != NULL; }
static uint64_t msg_id(const MsgGround *m) { return ((uint64_t)m->owner << 32) | m->serial; }

static int field_ok(void)
{
    return player() && RF4V(void *, RVA_g_currentMapTask) && !(gsf() & (GSF_ARRIVING | GSF_FADE | GSF_NO_WORLD))
        && mp_world_ready();
}

/* This player is in a menu: the field (bag/camp) menu flag, or its task pool paused (the camp menu, a talk).
 * An item actor spawned then never runs a tick of its own and its shadow was drawn over the menu (a
 * sword dropped by another player while this player's backpack was open, 2026-10-21): shared copies
 * and flight visuals wait until it closes. */
static int menu_up(void)
{
    uint8_t *p = player(), *task = p ? AT(uint8_t *, p, 0) : NULL, *pool = task ? AT(uint8_t *, task, 0x18) : NULL;
    return (gsf() & GSF_FIELD_MENU) || !pool || AT(uint32_t, pool, 112) || AT(uint32_t, pool, 116);
}

static void *tick_of(const uint8_t *a)
{
    uint8_t *t = AT(uint8_t *, a, 0);
    return t ? AT(void *, t, T_TICK) : NULL;
}
static int resting(const uint8_t *a) { return tick_of(a) == RF4(GI_RVA_ItemRestTick) && !AT(void *, a, A_CARRIER); }
static int dying(const uint8_t *a)   { return tick_of(a) == RF4(GI_RVA_PendingDestroyTick); }
static void kill_actor(uint8_t *a)   { if (a && !dying(a)) ((ActorFn)RF4(GI_RVA_Task_MarkForDestruction))(a); }

/* ---------------------------------------------------------------- lifetime (destroy wrapper) */

static void flight_forget(const uint8_t *a);
static void forget_actor(uint8_t *a)
{
    int i;
    flight_forget(a);
    for (i = 0; i < MAX_WATCH; i++) if (s_watch[i].used && s_watch[i].actor == a) s_watch[i].used = 0;
    for (i = 0; i < MAX_COPIES; i++)
        if (s_copy[i].used && s_copy[i].actor == a) {
            s_copy[i].actor = NULL;
            s_copy[i].gone = 1;
            s_copy[i].goneAt = tick();
            /* items outlive map changes, so a loss with the field up is the game's own (expiry, water,
             * eaten, a script), also on another place; behind a fade or a world unload it is not counted
             * (the host still lists the item, and this PC gets a copy back when it enters that place) */
            s_copy[i].goneCounts = (uint8_t)field_ok();
        }
}

/* The item task's destroy: forget the actor, then the original. Installed only over the original. */
static void __fastcall item_destroy_hook(void *actor, void *arg)
{
    forget_actor((uint8_t *)actor);
    ((DestroyFn)RF4(GI_RVA_ItemDestroy))(actor, arg);
}

static int hook_destroy(uint8_t *a)
{
    uint8_t *t = AT(uint8_t *, a, 0);
    if (!t) return 0;
    if (AT(void *, t, T_DESTROY) == RF4(GI_RVA_ItemDestroy)) AT(void *, t, T_DESTROY) = (void *)item_destroy_hook;
    return AT(void *, t, T_DESTROY) == (void *)item_destroy_hook;
}

/* ---------------------------------------------------------------- tables */

static Copy *copy_by_actor(const uint8_t *a)
{
    int i;
    for (i = 0; i < MAX_COPIES; i++) if (a && s_copy[i].used && !s_copy[i].gone && s_copy[i].actor == a) return &s_copy[i];
    return NULL;
}
static Copy *copy_by_id(uint64_t id, int echo)
{
    int i;
    for (i = 0; i < MAX_COPIES; i++)
        if (s_copy[i].used && s_copy[i].id == id && s_copy[i].echo == echo) return &s_copy[i];
    return NULL;
}
/* A copy whose actor is still there (a vanished one may wait for its report). */
static Copy *copy_live(uint64_t id, int echo)
{
    int i;
    for (i = 0; i < MAX_COPIES; i++)
        if (s_copy[i].used && !s_copy[i].gone && s_copy[i].id == id && s_copy[i].echo == echo) return &s_copy[i];
    return NULL;
}
static Copy *copy_new(void)
{
    int i;
    for (i = 0; i < MAX_COPIES; i++)
        if (!s_copy[i].used) { memset(&s_copy[i], 0, sizeof s_copy[i]); s_copy[i].used = 1; s_copy[i].seenAt = tick(); return &s_copy[i]; }
    return NULL;
}
static Watch *watch_of(const uint8_t *a)
{
    int i;
    for (i = 0; i < MAX_WATCH; i++) if (s_watch[i].used && s_watch[i].actor == a) return &s_watch[i];
    return NULL;
}
static void watch_add(uint8_t *a)
{
    int i;
    if (!a || watch_of(a) || copy_by_actor(a) || !hook_destroy(a)) return;
    for (i = 0; i < MAX_WATCH; i++)
        if (!s_watch[i].used) { s_watch[i].actor = a; s_watch[i].used = 1; s_watch[i].rest = 0; s_watch[i].canonical = 0; s_watch[i].since = tick(); return; }
}
static void watch_add_canonical(uint8_t *a)
{
    Watch *w;
    watch_add(a);
    if ((w = a ? watch_of(a) : NULL)) w->canonical = 1;
}
static Entry *entry_find(uint64_t id)
{
    int i;
    for (i = 0; i < MAX_ENTRIES; i++) if (s_ent[i].used && s_ent[i].id == id) return &s_ent[i];
    return NULL;
}

/* Remove every local copy of `id` except `keep` (and their queued spawns); a copy still on the
 * ground is destroyed the way the game destroys an item. */
static void copies_drop_id(uint64_t id, const uint8_t *keep)
{
    int i;
    for (i = 0; i < MAX_COPIES; i++)
        if (s_copy[i].used && s_copy[i].id == id) {
            uint8_t *a = s_copy[i].actor;
            s_copy[i].used = 0;
            if (a && a != keep && !s_copy[i].gone && !AT(void *, a, A_CARRIER)) kill_actor(a);
        }
    for (i = 0; i < MAX_PENDING; i++) if (s_pend[i].used && msg_id(&s_pend[i].m) == id) s_pend[i].used = 0;
}

static void clear_local(int destroyCopies)
{
    int i;
    if (destroyCopies)
        for (i = 0; i < MAX_COPIES; i++)
            if (s_copy[i].used && !s_copy[i].gone && !s_copy[i].origin && s_copy[i].actor && !AT(void *, s_copy[i].actor, A_CARRIER))
                kill_actor(s_copy[i].actor);
    memset(s_copy, 0, sizeof s_copy);
    memset(s_watch, 0, sizeof s_watch);
    memset(s_pend, 0, sizeof s_pend);
}

static void note_unshared(void)
{
    int i;
    for (i = 0; i < MAX_COPIES && s_unsharedN < MAX_COPIES; i++)
        if (s_copy[i].used && s_copy[i].origin && !s_copy[i].echo && !s_copy[i].gone && s_copy[i].actor)
            s_unshared[s_unsharedN++] = s_copy[i].id;
}

/* ---------------------------------------------------------------- messages */

static void msg_init(MsgGround *m, int kind, uint64_t id)
{
    memset(m, 0, sizeof *m);
    m->type = M_GROUND;
    m->kind = (uint8_t)kind;
    m->from = (uint8_t)s_me;
    m->ver = GI_VER;
    m->owner = (uint8_t)(id >> 32);
    m->serial = (uint32_t)id;
}
static void send_host(int kind, uint64_t id, int arg)
{
    MsgGround m;
    msg_init(&m, kind, id);
    m.arg = (uint8_t)arg;
    mp_ground_send(0, &m, sizeof m);
}

static int peer_on(int p, uint16_t room, uint32_t place)
{
    return p > 0 && p < 4 && mp_peer_synced(p) && s_pOn[p] && s_pRoom[p] == room && s_pPlace[p] == place;
}

static void entry_msg(const Entry *e, MsgGround *m, int kind)
{
    msg_init(m, kind, e->id);
    m->from = 0;
    m->room = e->room; m->place = e->place; m->x = e->x; m->y = e->y;
    memcpy(m->item, e->rec, sizeof m->item);
}

static void queue_spawn(const MsgGround *m, int echo)
{
    int i, old = 0;
    for (i = 0; i < MAX_PENDING; i++)
        if (s_pend[i].used && msg_id(&s_pend[i].m) == msg_id(m) && s_pend[i].echo == echo) { s_pend[i].m = *m; s_pend[i].at = tick(); return; }
    for (i = 0; i < MAX_PENDING; i++) {
        if (!s_pend[i].used) break;
        if (s_pend[i].at < s_pend[old].at) old = i;
    }
    if (i == MAX_PENDING) i = old;   /* full: the oldest goes */
    s_pend[i].m = *m;
    s_pend[i].at = tick();
    s_pend[i].used = 1;
    s_pend[i].echo = (uint8_t)echo;
}

/* ---------------------------------------------------------------- host table */

static void local_despawn(uint64_t id, int toast)
{
    if (s_claim.active && s_claim.id == id) {
        s_claim.active = 0;
        if (toast) hud_toast("Someone else picked that up");
    }
    copies_drop_id(id, NULL);
}

/* Remove an entry everywhere: DESPAWN to every synced guest but `except`, and this PC's copies when
 * local (the host's own pickup has already removed them). */
static void remove_entry(Entry *e, int except, int reason, int local)
{
    MsgGround m;
    int p;
    entry_msg(e, &m, GI_DESPAWN);
    m.arg = (uint8_t)reason;
    for (p = 1; p < 4; p++) if (p != except && mp_peer_synced(p)) mp_ground_send(p, &m, sizeof m);
    if (local) local_despawn(e->id, 0);
    s_removed[s_removedPos++ % REMOVED_RING] = e->id;
    e->used = 0;
}

static int removed_before(uint64_t id)
{
    int i;
    for (i = 0; i < REMOVED_RING; i++) if (s_removed[i] == id) return 1;
    return 0;
}

/* A new shared item from player `from` (0 = the host). Returns 1 (added or known), 0 when the table
 * is full, -1 when that id was taken or went earlier (a late re-announce). */
static int host_spawn(int from, const MsgGround *m)
{
    Entry *e = NULL;
    int i, p;
    uint64_t id = msg_id(m);
    if (!id) return 0;
    if (entry_find(id)) return 1;
    if (removed_before(id)) return -1;
    for (i = 0; i < MAX_ENTRIES; i++) if (!s_ent[i].used) { e = &s_ent[i]; break; }
    if (!e) return 0;
    memset(e, 0, sizeof *e);
    e->used = 1; e->id = id; e->room = m->room; e->place = m->place; e->x = m->x; e->y = m->y;
    memcpy(e->rec, m->item, sizeof e->rec);
    e->claimBy = -1;
    {
        MsgGround out;
        entry_msg(e, &out, GI_SPAWN);
        for (p = 1; p < 4; p++) if (p != from && peer_on(p, e->room, e->place)) mp_ground_send(p, &out, sizeof out);
        if (from != 0 && s_settled && s_room == e->room && s_place == e->place) queue_spawn(&out, 0);
        if (from == 0 && s_echo) queue_spawn(&out, 1);
    }
    return 1;
}

/* Player p arrived on (room, place): every live item there goes to it (p = 0: this PC's copies).
 * all (a guest after a full snapshot): every live item of every place, so it can drop the ones the
 * host no longer has. */
static void furn_send_all(int p);
static void host_enter(int p, uint16_t room, uint32_t place, int all)
{
    int i;
    if (p > 0 && p < 4) { s_pOn[p] = room != 0xFFFF; s_pRoom[p] = room; s_pPlace[p] = place; }
    if (p > 0 && p < 4) furn_send_all(p);   /* who carries which furniture (it may have spawned their actors) */
    if (room == 0xFFFF && !all) return;
    for (i = 0; i < MAX_ENTRIES; i++) {
        MsgGround m;
        if (!s_ent[i].used || (!all && (s_ent[i].room != room || s_ent[i].place != place))) continue;
        entry_msg(&s_ent[i], &m, GI_SPAWN);
        if (p == 0) { queue_spawn(&m, 0); if (s_echo) queue_spawn(&m, 1); }
        else mp_ground_send(p, &m, sizeof m);
    }
}

static int host_claim(int p, uint64_t id)
{
    Entry *e = entry_find(id);
    if (!e) return GIG_GONE;
    if (e->claimBy >= 0 && e->claimBy != p) return GIG_CLAIMED;
    e->claimBy = p;
    e->claimAt = tick();
    return GIG_GRANTED;
}

static void host_taken(int p, uint64_t id)
{
    Entry *e = entry_find(id);
    if (!e) return;
    if (e->claimBy >= 0 && e->claimBy != p)
        mp_log("ground items: player %d took item %u/%u that player %d holds a grant for", p + 1, (unsigned)(id >> 32), (unsigned)id, e->claimBy + 1);
    remove_entry(e, p, GID_TAKEN, p != 0);
}

static void host_release(int p, uint64_t id)
{
    Entry *e = entry_find(id);
    if (e && e->claimBy == p) e->claimBy = -1;
}

static void host_gone(int p, uint64_t id)
{
    Entry *e = entry_find(id);
    if (!e || (e->claimBy >= 0 && e->claimBy != p)) return;   /* someone is picking it up: that decides */
    remove_entry(e, p, GID_GONE, 1);
}

/* Entries of places nobody is on stay: the game keeps item actors across map changes and nights
 * (each PC that has the item still has it there), so an entry ends only when it is taken, gone, or
 * its owner leaves the session. */
static void host_tick(void)
{
    int i, p;
    for (p = 1; p < 4; p++) if (!mp_peer_synced(p)) s_pOn[p] = 0;
    for (i = 0; i < MAX_ENTRIES; i++)
        if (s_ent[i].used && s_ent[i].claimBy >= 0 && tick() - s_ent[i].claimAt > CLAIM_TIMEOUT) s_ent[i].claimBy = -1;
}

/* ---------------------------------------------------------------- sharing and pickup */

static void report_gone(uint64_t id)
{
    if (mp_is_host()) host_gone(0, id);
    else send_host(GI_GONE, id, 0);
}

static void report_taken(uint64_t id)
{
    if (mp_is_host()) host_taken(0, id);
    else send_host(GI_TAKEN, id, 0);
}

static void report_release(uint64_t id)
{
    if (mp_is_host()) host_release(0, id);
    else send_host(GI_RELEASE, id, 0);
}

static int can_share(void)
{
    return s_settled && field_ok() && !in_scene() && (mp_is_host() || s_enterValid);
}

/* The item is shared where it lies: the room of its actor (mapjthrow 2026-10-23). That is this
 * player's room, except for an item a map exit moved to the neighbouring map (it rests at the exit's
 * arrival point there, flight_logic.h) or one that came to rest after the player left the room;
 * before, both were shared on this player's place at their coordinates there, so nobody saw the item
 * in the room it was in, and the copies spawned at those coordinates in the wrong room could vanish
 * (GI_GONE) and take the thrower's real item with them. In another maze room (the cell is unknown
 * here) it stays local. */
static void share(uint8_t *a)
{
    MsgGround m;
    Copy *c;
    uint64_t id;
    uint16_t room = AT(uint16_t, a, A_ROOM_ID);
    uint32_t place;
    if (!fl_item_place(room, s_room, s_place, &place)) {
        mp_log("ground items: item %u rests in maze room %u, not on this place; it stays local", AT(uint16_t, a, A_RECORD) & 0x7FF, room);
        return;
    }
    if (!(c = copy_new())) { mp_log("ground items: too many shared items here; item %u stays local", AT(uint16_t, a, A_RECORD) & 0x7FF); return; }
    if (!++s_serial) ++s_serial;
    id = ((uint64_t)(uint8_t)s_me << 32) | s_serial;
    c->id = id; c->actor = a; c->origin = 1; c->room = room; c->place = place;
    msg_init(&m, GI_SPAWN, id);
    m.room = room; m.place = place;
    m.x = AT(int32_t, a, A_X); m.y = AT(int32_t, a, A_Y);
    memcpy(m.item, a + A_RECORD, sizeof m.item);
    if (mp_is_host()) {
        if (host_spawn(0, &m) <= 0) { c->used = 0; mp_log("ground items: the table is full; item %u stays local", AT(uint16_t, a, A_RECORD) & 0x7FF); return; }
    } else mp_ground_send(0, &m, sizeof m);
    mp_log("ground items: shared item %u x%u as %u/%u at (%d, %d) room %u%s", AT(uint16_t, a, A_RECORD) & 0x7FF, AT(uint16_t, a, A_RECORD) >> 11,
           (unsigned)s_me, s_serial, m.x >> 12, m.y >> 12, room, room != s_room ? " (not this player's room)" : "");
}

/* After the game's pickup ran on a shared item: it is in the hand now (this player's own item from
 * here on; thrown again it is shared under a new id), and every other copy goes. */
static void finish_pickup(uint64_t id, uint8_t *a)
{
    uint8_t *p = player();
    if (p && AT(uint8_t *, p, A_CARRIER) == a) {
        copies_drop_id(id, a);
        watch_add(a);
        report_taken(id);
        mp_log("ground items: picked up %u/%u", (unsigned)(id >> 32), (unsigned)id);
    } else {
        report_release(id);
        mp_log("ground items: pickup of %u/%u did not happen; released", (unsigned)(id >> 32), (unsigned)id);
    }
}

static void refused(uint64_t id, int why)
{
    if (why == GIG_GONE) { local_despawn(id, 0); hud_toast("Someone else picked that up"); }
    else hud_toast("Someone else is picking that up");
}

/* drops are watched while paused too: they are shared once sharing resumes */
static int live(void) { return s_ok && (s_active || s_paused) && tick() - s_lastTick <= 2; }

/* ---------------------------------------------------------------- search spots
 * SearchItemMng (task made in GameSystems_Init; tick SearchItemMng_TickRollAndSpawnDailySpots +0x231E80)
 * puts up to two items on a map when the player enters it (SearchItem_RollSpotsAndSpawnFromArchive
 * +0x231FF0): spots and items come from Calendar_DerivedDailyRandStream, so every PC picks the same
 * ones on a day; the entry roll itself (50 %) is the gameplay RNG and differs. Work +220 = the map id,
 * +224 / +232 = the two item actors (Item_SpawnVisualTask, x/y at actor +0x58 / +0x5C, flag +568 bit 4
 * until picked up). Only the per-map "taken today" bit is saved, and it is a synced region; the item
 * actors are each PC's own, so an item one player picked up still lay on the other player's map and
 * could be taken again. A pickup of one of them (the pickup site above) is arbitrated by the host like
 * a shared item (first claim wins: GI_SPOT_CLAIM / GI_SPOT_GRANT, the host's own press is decided at
 * once), then sent to every player (GI_SPOT: map, x, y, the day's seed), and every PC removes the item
 * at that spot from its manager's slots, now and whenever it spawns one there later that day. */
#define SPOT_MAX    64
#define SPOT_CLAIMS 8
static uint8_t *s_spotMng;
static struct { uint32_t seed; uint16_t map; int32_t x, y; } s_spot[SPOT_MAX];
static int s_spotN, s_spotNext;
/* host: spots a player holds a grant for (by = player index; freed after CLAIM_TIMEOUT) */
static struct { uint32_t seed, at; uint16_t map; int32_t x, y; int by; uint8_t used; } s_spotClaim[SPOT_CLAIMS];
typedef void *(__fastcall *RollSpotsFn)(void *mng, void *spots, void *archive);

static uint32_t day_seed(void) { return RF4V(uint32_t, GI_RVA_g_calendarDailyRandomSeed); }

static int spot_taken(uint16_t map, int32_t x, int32_t y)
{
    int i;
    uint32_t seed = day_seed();
    for (i = 0; i < s_spotN; i++)
        if (s_spot[i].seed == seed && s_spot[i].map == map && s_spot[i].x == x && s_spot[i].y == y) return 1;
    return 0;
}

static void spot_note(uint32_t seed, uint16_t map, int32_t x, int32_t y)
{
    if (seed != day_seed() || spot_taken(map, x, y)) return;
    s_spot[s_spotNext].seed = seed; s_spot[s_spotNext].map = map; s_spot[s_spotNext].x = x; s_spot[s_spotNext].y = y;
    s_spotNext = (s_spotNext + 1) % SPOT_MAX;
    if (s_spotN < SPOT_MAX) s_spotN++;
}

/* the manager's live item in slot k (0/1), or NULL */
static uint8_t *spot_item(int k)
{
    uint8_t *a;
    if (!s_spotMng) return NULL;
    a = AT(uint8_t *, s_spotMng, 224 + 8 * k);
    if (!a || dying(a) || !(AT(uint32_t, a, 568) & 4)) return NULL;
    return a;
}

/* One-time pickups (MOBJ 35, Actor_SpawnOneTimeItemAndSetFlag +0x149980: 28 records on 11 maps, FIELD_08 /
 * 14..17, DUNG_A04, ...): unless its zone-2 flag (record +52) is set, a chance roll (record +32 / 255) and an
 * item roll (Mushroom 48..53) with the gameplay RNG, Item_SpawnVisualTask (E8 +0x149B2E) at the spot, then
 * the flag. Each PC rolled its own, so a player could see a mushroom the other did not, and both could take
 * one. In a session the rolls use a seed every PC shares (the day's seed, the room, the spot), so every PC
 * makes the same mushroom at the same spot, and its pickup goes the search-spot way: the host decides, the
 * others' copy goes. The gameplay RNG is put back after the call. */
#define GI_RVA_g_mapObjTypeInitTable 0x4CF530
#define GI_RVA_Init_OneTimeItem      0x149980
#define GI_RVA_OneTimeSpawnSite      0x149B2E   /* E8 Item_SpawnVisualTask in Actor_SpawnOneTimeItemAndSetFlag */
#define ONE_MAX 8
static struct { uint8_t *a; uint16_t map; } s_once[ONE_MAX];
static int s_onceNext, s_inOnce, s_onceOk;
static uint8_t *s_onceItem;
typedef uint64_t (__fastcall *OnceInitFn)(void *actor, void *desc);
typedef void *(__fastcall *SpawnVisFn)(void *parent, void *record);

static uint8_t *once_item(int i)
{
    uint8_t *a = s_once[i].a;
    if (!a) return NULL;
    if (dying(a) || AT(uint16_t, a, 0x54) != s_once[i].map) { s_once[i].a = NULL; return NULL; }
    return a;
}
static int once_index(const void *a)
{
    int i;
    for (i = 0; a && i < ONE_MAX; i++) if (s_once[i].a == (const uint8_t *)a && once_item(i)) return i;
    return -1;
}

static void *__fastcall once_spawn_hook(void *parent, void *record)
{
    void *t = ((SpawnVisFn)RF4(GI_RVA_Item_SpawnVisualTask))(parent, record);
    if (s_inOnce && t) s_onceItem = AT(uint8_t *, (uint8_t *)t, 0xB0);
    return t;
}

static uint64_t __fastcall once_init(void *actor, void *desc)
{
    uint8_t *a = (uint8_t *)actor;
    uint64_t rng = RF4V(uint64_t, GI_RVA_g_mmixRandomState), r;
    uint16_t room = RF4V(uint16_t, RVA_g_currentRoomId);
    int shared = s_active && a;
    if (shared) {
        uint64_t seed = (uint64_t)day_seed() * 0x9E3779B97F4A7C15ull ^ ((uint64_t)room << 40)
                      ^ ((uint64_t)(uint32_t)(AT(int32_t, a, A_X) >> 12) << 20) ^ (uint32_t)(AT(int32_t, a, A_Y) >> 12);
        RF4V(uint64_t, GI_RVA_g_mmixRandomState) = seed;
    }
    s_inOnce = 1; s_onceItem = NULL;
    r = ((OnceInitFn)RF4(GI_RVA_Init_OneTimeItem))(actor, desc);
    s_inOnce = 0;
    if (shared) RF4V(uint64_t, GI_RVA_g_mmixRandomState) = rng;
    if (shared && s_onceItem) {
        s_once[s_onceNext].a = s_onceItem; s_once[s_onceNext].map = room;
        s_onceNext = (s_onceNext + 1) % ONE_MAX;
        mp_log("ground items: one-time pickup item %u on map %u (%d, %d), the same on every PC",
               AT(uint16_t, s_onceItem, A_RECORD) & 0x7FF, room, AT(int32_t, s_onceItem, A_X) >> 12, AT(int32_t, s_onceItem, A_Y) >> 12);
    }
    return r;
}

/* `a` is one of the manager's live search-spot items, or a one-time pickup */
static int is_spot_item(const void *a)
{
    int k;
    if (!a) return 0;
    for (k = 0; k < 2; k++) if (spot_item(k) == (const uint8_t *)a) return 1;
    return once_index(a) >= 0;
}
static uint16_t spot_map_of(const uint8_t *a)
{
    int i = once_index(a);
    return i >= 0 ? s_once[i].map : AT(uint16_t, s_spotMng, 220);
}

/* remove this PC's items on spots taken elsewhere today */
static void spot_sweep(void)
{
    int k;
    uint16_t map;
    if (!s_spotN) return;
    __try {
        for (k = 0; k < ONE_MAX; k++) {
            uint8_t *a = once_item(k);
            if (a && !AT(void *, a, A_CARRIER) && spot_taken(s_once[k].map, AT(int32_t, a, A_X), AT(int32_t, a, A_Y))) {
                kill_actor(a);
                s_once[k].a = NULL;
                mp_log("ground items: one-time pickup on map %u (%d, %d) was picked up by another player; removed here",
                       s_once[k].map, AT(int32_t, a, A_X) >> 12, AT(int32_t, a, A_Y) >> 12);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { memset(s_once, 0, sizeof s_once); }
    if (!s_spotMng) return;
    __try {
        map = AT(uint16_t, s_spotMng, 220);
        for (k = 0; k < 2; k++) {
            uint8_t *a = spot_item(k);
            if (a && !AT(void *, a, A_CARRIER) && spot_taken(map, AT(int32_t, a, A_X), AT(int32_t, a, A_Y))) {
                /* +568 bit 4 cleared first, as a pickup does: the manager's next tick then clears its slot
                 * (and sets the map's taken-today bit, shared anyway); killed with the bit set, the slot
                 * kept pointing at the freed actor */
                AT(uint32_t, a, 568) &= ~4u;
                kill_actor(a);
                mp_log("ground items: search spot on map %u (%d, %d) was picked up by another player; removed here",
                       map, AT(int32_t, a, A_X) >> 12, AT(int32_t, a, A_Y) >> 12);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { s_spotMng = NULL; }
}

static void *__fastcall spot_roll_hook(void *mng, void *spots, void *archive)
{
    void *r = ((RollSpotsFn)RF4(GI_RVA_SearchItem_RollSpots))(mng, spots, archive);
    s_spotMng = (uint8_t *)mng;
    spot_sweep();
    return r;
}

/* the spot message for this PC's search-spot item `a` (built before the pickup clears +568 bit 4) */
static void spot_msg(MsgGround *m, int kind, const uint8_t *a)
{
    msg_init(m, kind, 0);
    m->room = spot_map_of(a);
    m->place = day_seed();
    m->x = AT(int32_t, a, A_X);
    m->y = AT(int32_t, a, A_Y);
    memcpy(m->item, a + A_RECORD, sizeof m->item);
}

/* the pickup of the spot in `m` happened here: every player removes the item at that spot */
static void spot_send(const MsgGround *m)
{
    spot_note(m->place, m->room, m->x, m->y);
    if (mp_is_host()) { int p; for (p = 1; p < 4; p++) if (mp_peer_synced(p)) mp_ground_send(p, m, sizeof *m); }
    else mp_ground_send(0, m, sizeof *m);
    mp_log("ground items: picked up the search spot item %u on map %u (%d, %d); sent to everyone",
           *(const uint16_t *)m->item & 0x7FF, m->room, m->x >> 12, m->y >> 12);
}

static int spot_same(int i, uint32_t seed, uint16_t map, int32_t x, int32_t y)
{
    return s_spotClaim[i].used && s_spotClaim[i].seed == seed && s_spotClaim[i].map == map && s_spotClaim[i].x == x && s_spotClaim[i].y == y;
}

/* host: player p asks to pick up the spot item at (map, x, y) of day `seed`. First claim wins. */
static int host_spot_claim(int p, uint32_t seed, uint16_t map, int32_t x, int32_t y)
{
    int i, fr = -1;
    /* another day's spot (a guest whose day change has not arrived yet): "try again", not "taken", which
     * would note it taken for the guest's day and remove its item */
    if (seed != day_seed()) return GIG_CLAIMED;
    if (spot_taken(map, x, y)) return GIG_GONE;
    for (i = 0; i < SPOT_CLAIMS; i++) {
        if (s_spotClaim[i].used && tick() - s_spotClaim[i].at > CLAIM_TIMEOUT) s_spotClaim[i].used = 0;
        if (!s_spotClaim[i].used) { if (fr < 0) fr = i; continue; }
        if (spot_same(i, seed, map, x, y)) {
            if (s_spotClaim[i].by != p) return GIG_CLAIMED;
            s_spotClaim[i].at = tick();
            return GIG_GRANTED;
        }
    }
    if (fr < 0) return GIG_CLAIMED;   /* eight pickups in flight at once: try again */
    s_spotClaim[fr].used = 1; s_spotClaim[fr].seed = seed; s_spotClaim[fr].map = map;
    s_spotClaim[fr].x = x; s_spotClaim[fr].y = y; s_spotClaim[fr].by = p; s_spotClaim[fr].at = tick();
    return GIG_GRANTED;
}

/* host: the grant for that spot ends (taken: any holder; released: only player p's own, p >= 0) */
static void host_spot_clear(int p, uint32_t seed, uint16_t map, int32_t x, int32_t y)
{
    int i;
    for (i = 0; i < SPOT_CLAIMS; i++)
        if (spot_same(i, seed, map, x, y) && (p < 0 || s_spotClaim[i].by == p)) s_spotClaim[i].used = 0;
}

static void spot_refused(uint32_t seed, uint16_t map, int32_t x, int32_t y, int why)
{
    if (why == GIG_GONE) {   /* taken already: it goes here too */
        spot_note(seed, map, x, y);
        spot_sweep();
        hud_toast("Someone else picked that up");
    } else hud_toast("Someone else is picking that up");
}

static void spot_release(void)
{
    MsgGround m;
    msg_init(&m, GI_SPOT_RELEASE, 0);
    m.room = s_claim.map; m.place = s_claim.seed; m.x = s_claim.x; m.y = s_claim.y;
    mp_ground_send(0, &m, sizeof m);
}

/* my player pressed pickup on this PC's search-spot item `a` (sharing runs) */
static void spot_press(void *pl, uint8_t *a)
{
    PickFn orig = (PickFn)RF4(GI_RVA_Player_PickUpOrCarry);
    MsgGround m;
    uint8_t *stats;
    spot_msg(&m, GI_SPOT, a);
    if (mp_is_host()) {
        int r = host_spot_claim(0, m.place, m.room, m.x, m.y);
        if (r != GIG_GRANTED) { spot_refused(m.place, m.room, m.x, m.y, r); return; }
        orig(pl, a);
        host_spot_clear(-1, m.place, m.room, m.x, m.y);
        spot_send(&m);
        return;
    }
    if (s_claim.active) return;   /* one request at a time; this press is dropped */
    stats = AT(uint8_t *, pl, ACTOR_STATS);
    memset(&s_claim, 0, sizeof s_claim);
    s_claim.active = 1;
    s_claim.spot = 1;
    s_claim.actor = a;
    s_claim.map = m.room; s_claim.seed = m.place; s_claim.x = m.x; s_claim.y = m.y;
    s_claim.held = stats ? AT(uint16_t, stats, STATS_HELD) : 0;
    s_claim.sentAt = tick();
    m.kind = GI_SPOT_CLAIM;
    mp_ground_send(0, &m, sizeof m);
}

/* E8 at +0x1673BB: the game decided to pick up `target`. A shared item or a search-spot item asks the
 * host first. */
static void __fastcall pickup_hook(void *pl, void *target)
{
    PickFn orig = (PickFn)RF4(GI_RVA_Player_PickUpOrCarry);
    Copy *c;
    uint8_t *stats;
    int spot = 0;
    if (!s_ok || tick() - s_lastTick > 2 || pl != (void *)player()) { orig(pl, target); return; }
    if (s_active) __try { spot = is_spot_item(target); } __except (EXCEPTION_EXECUTE_HANDLER) { s_spotMng = NULL; spot = 0; }
    if (spot) { spot_press(pl, (uint8_t *)target); return; }
    if (!(c = copy_by_actor((uint8_t *)target))) { orig(pl, target); return; }
    if (!s_active && !mp_is_host()) { hud_toast("Reconnecting to the host - try again in a moment"); return; }   /* paused: no arbitration */
    if (mp_is_host()) {   /* also while paused: the host's table decides */
        uint64_t id = c->id;
        int r = host_claim(0, id);
        if (r == GIG_GRANTED) { orig(pl, target); finish_pickup(id, (uint8_t *)target); }
        else refused(id, r);
        return;
    }
    if (s_claim.active) return;   /* one request at a time; this press is dropped */
    stats = AT(uint8_t *, pl, ACTOR_STATS);
    memset(&s_claim, 0, sizeof s_claim);
    s_claim.active = 1;
    s_claim.id = c->id;
    s_claim.held = stats ? AT(uint16_t, stats, STATS_HELD) : 0;
    s_claim.sentAt = tick();
    send_host(GI_CLAIM, c->id, 0);
}

/* the item actor of an item task the game just made: watched until it rests, then shared */
static void watch_task(uint8_t *task)
{
    if (task && live()) {
        uint8_t *a = AT(uint8_t *, task, TASK_WORK_BUFFER);
        if (a && (AT(uint32_t, a, A_STATUS) & SF_ITEM)) watch_add(a);
    }
}

/* A canonical kill drop must not be lost just because the ground-item heartbeat is a tick stale at
 * the instant the game spawns it. Queue it while sharing is active or briefly paused; scan_watches
 * will share it after the session tick resumes. */
static void watch_task_canonical(uint8_t *task)
{
    uint8_t *a;
    if (!task) return;
    if (!live() && (!s_ok || !(s_active || s_paused))) return;
    a = AT(uint8_t *, task, TASK_WORK_BUFFER);
    if (a && (AT(uint32_t, a, A_STATUS) & SF_ITEM)) watch_add_canonical(a);
}

/* E8 at the drop sites: the original, then watch the item until it rests. */
static void *__fastcall drop_hook(void *rec, int x, int y, char exact)
{
    uint8_t *task = (uint8_t *)((DropFn)RF4(GI_RVA_ItemDrop_SpawnInWorld))(rec, x, y, exact);
    watch_task(task);
    return task;
}

/* Boss cleanup runs seconds after Boss_BeginDefeatSequence on every boss mirror. Keep its actor identity
 * around each synchronous ItemDrop call so the map authority (or the killer with killer_loot) is the
 * only PC that rolls a shared set. The other copies still call the game's drop routine to preserve RNG
 * and discovery side effects, then immediately destroy the unshared visual. */
static void __fastcall cleanup_hook(void *actor)
{
    int prevMode = s_cleanupMode;
    s_cleanupMode = monsters_boss_drop_mode(actor);
    s_cleanupOrig(actor);
    monsters_boss_drop_done(actor);
    s_cleanupMode = prevMode;
}

static int install_cleanup_hook(void)
{
    static const uint8_t signature[10] = { 0x40,0x55,0x53,0x48,0x8D,0x6C,0x24,0xD8,0x48,0x81 };
    const size_t patchLen = 8; /* end on an instruction boundary; validate the full signature */
    uint8_t *site = (uint8_t *)RF4(GI_RVA_Actor_OnDefeatedCleanup), *block, *thunk, *tramp, jmp[8];
    int32_t rel;
    if (memcmp(site, signature, sizeof signature)) return 0;
    block = exec_alloc(48);
    if (!block) return 0;
    thunk = block; tramp = block + 16;
    thunk[0] = 0xFF; thunk[1] = 0x25; *(uint32_t *)(thunk + 2) = 0; *(uint64_t *)(thunk + 6) = (uint64_t)(uintptr_t)cleanup_hook;
    memcpy(tramp, signature, patchLen);
    tramp[8] = 0xFF; tramp[9] = 0x25; *(uint32_t *)(tramp + 10) = 0;
    *(uint64_t *)(tramp + 14) = (uint64_t)(uintptr_t)(site + patchLen);
    FlushInstructionCache(GetCurrentProcess(), thunk, 16);
    FlushInstructionCache(GetCurrentProcess(), tramp, 32);
    s_cleanupOrig = (CleanupFn)(void *)tramp;
    rel = (int32_t)(thunk - (site + 5));
    jmp[0] = 0xE9; memcpy(jmp + 1, &rel, 4); memset(jmp + 5, 0x90, 3);
    if (!patch_bytes(GI_RVA_Actor_OnDefeatedCleanup, signature, jmp, sizeof jmp, "Actor_OnDefeatedCleanup (shared boss drops)")) {
        s_cleanupOrig = NULL;
        return 0;
    }
    return 1;
}

/* E8 at +0xA93E2 is the regular kill drop-table roll. Ordinary monster loot follows the existing
 * killer_loot option. Boss cleanup uses s_cleanupMode to share exactly one boss loot roll. */
static void *__fastcall kill_drop_hook(void *rec, int x, int y, char exact)
{
    uint8_t *task = (uint8_t *)((DropFn)RF4(GI_RVA_ItemDrop_SpawnInWorld))(rec, x, y, exact);
    if (s_cleanupMode == 2) kill_actor(task ? AT(uint8_t *, task, TASK_WORK_BUFFER) : NULL);
    else if (s_cleanupMode == 1 || options_get(OPT_KILLER_LOOT)) watch_task_canonical(task);
    return task;
}

/* +0xA94EA / +0xA95DA: boss crystals and orbs, which are generated by each local defeat sequence. */
static void *__fastcall boss_drop_hook(void *rec, int x, int y, char exact)
{
    uint8_t *task = (uint8_t *)((DropFn)RF4(GI_RVA_ItemDrop_SpawnInWorld))(rec, x, y, exact);
    if (s_cleanupMode == 2) kill_actor(task ? AT(uint8_t *, task, TASK_WORK_BUFFER) : NULL);
    else if (s_cleanupMode == 1) watch_task_canonical(task);
    return task;
}

/* E8 at +0x17AD76 (ProcDungeon_ScatterRandomFloorItems, maze cells 442..453): the cell's floor items.
 * A maze cell's contents spawn on the place's authority only (monsters.c withholds the spawn selector
 * elsewhere and copies the populated cell type), so they exist once and are shared from there. The
 * caller places the item (+0x58 / +0x5C) after this returns; it is shared once it rests. */
static void *__fastcall floor_item_hook(void *parent, void *rec)
{
    uint8_t *task = (uint8_t *)((VisualFn)RF4(GI_RVA_Item_SpawnVisualTask))(parent, rec);
    watch_task(task);
    return task;
}

/* barnsync.c: a barn produce item this PC just rolled (MonsterFarm_TickDailyProduceDrop +0x1E2500, an
 * Item_SpawnVisualTask item kept in the farm manager +352): the roll runs on one PC only (the host
 * arbitrates it), so the item is shared like a maze floor item once it rests. */
void grounditems_share_item(void *itemActor)
{
    uint8_t *a = (uint8_t *)itemActor;
    __try { if (a && live() && (AT(uint32_t, a, A_STATUS) & SF_ITEM)) watch_add(a); } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

/* The granted pickup runs only from the states the game's own press accepts. A search-spot item is
 * this PC's own item where the spawner put it (not necessarily on the resting tick). */
static int pickup_gates(uint8_t *a, int spot)
{
    uint8_t *p = player(), *pt, *stats, *inner;
    void *tk;
    int32_t dx, dy;
    if (!p || !a || !field_ok() || in_scene()) return 0;
    if (!(pt = AT(uint8_t *, p, 0))) return 0;
    tk = AT(void *, pt, T_TICK);
    if (tk != RF4(GI_RVA_Player_TickIdle) && tk != RF4(GI_RVA_Player_TickMovementStep) && tk != RF4(GI_RVA_Player_TickHoldingItem)) return 0;
    if (AT(uint32_t, p, A_STATUS) & SF_RIDING) return 0;
    stats = AT(uint8_t *, p, ACTOR_STATS);
    inner = AT(uint8_t *, p, ACTOR_INNER);
    if (!stats || !inner || AT(uint16_t, stats, STATS_HELD) != s_claim.held) return 0;
    if ((AT(uint32_t, inner, INNER_ACTION) & 0x108) || inner[INNER_COOLDOWN]) return 0;
    if (dying(a) || (spot ? AT(void *, a, A_CARRIER) != NULL : !resting(a))) return 0;
    dx = AT(int32_t, a, A_X) - AT(int32_t, p, A_X);
    dy = AT(int32_t, a, A_Y) - AT(int32_t, p, A_Y);
    return dx >= -PICK_RANGE && dx <= PICK_RANGE && dy >= -PICK_RANGE && dy <= PICK_RANGE;
}

/* guest: a granted search-spot pickup */
static void spot_claim_tick(void)
{
    uint8_t *a = NULL;
    int ok = 0;
    __try {
        if (is_spot_item(s_claim.actor) && s_claim.seed == day_seed() && AT(uint16_t, s_spotMng, 220) == s_claim.map) a = s_claim.actor;
        ok = a && pickup_gates(a, 1);
    } __except (EXCEPTION_EXECUTE_HANDLER) { s_spotMng = NULL; a = NULL; ok = 0; }
    if (!a) { spot_release(); s_claim.active = 0; return; }
    if (ok) {
        MsgGround m;
        spot_msg(&m, GI_SPOT, a);
        s_claim.active = 0;
        ((PickFn)RF4(GI_RVA_Player_PickUpOrCarry))(player(), a);
        spot_send(&m);   /* the host ends the grant and relays it */
    } else if (tick() - s_claim.grantedAt > GRANT_WAIT) {
        spot_release();
        s_claim.active = 0;
        mp_log("ground items: granted search spot pickup on map %u not possible any more; released", s_claim.map);
    }
}

static void claim_tick(void)
{
    Copy *c;
    if (!s_claim.active) return;
    if (!s_claim.granted) {
        if (tick() - s_claim.sentAt > REPLY_WAIT) s_claim.active = 0;
        return;
    }
    if (s_claim.spot) { spot_claim_tick(); return; }
    c = copy_live(s_claim.id, 0);
    if (!c || c->gone || !c->actor) { send_host(GI_RELEASE, s_claim.id, 0); s_claim.active = 0; return; }
    if (pickup_gates(c->actor, 0)) {
        uint8_t *a = c->actor;
        uint64_t id = s_claim.id;
        s_claim.active = 0;
        ((PickFn)RF4(GI_RVA_Player_PickUpOrCarry))(player(), a);
        finish_pickup(id, a);
    } else if (tick() - s_claim.grantedAt > GRANT_WAIT) {
        send_host(GI_RELEASE, s_claim.id, 0);
        s_claim.active = 0;
        mp_log("ground items: granted pickup of %u/%u not possible any more; released", (unsigned)(s_claim.id >> 32), (unsigned)s_claim.id);
    }
}

/* ---------------------------------------------------------------- per-frame scans */

static void scan_copies(void)
{
    int i;
    for (i = 0; i < MAX_COPIES; i++) {
        Copy *c = &s_copy[i];
        uint8_t *a, *carrier;
        if (!c->used) continue;
        if (c->gone) {
            if (tick() - c->goneAt >= GONE_DELAY) {
                uint64_t id = c->id;
                int counts = c->goneCounts && field_ok();
                c->used = 0;
                if (counts) { report_gone(id); mp_log("ground items: %u/%u vanished here (expired or used up)", (unsigned)(id >> 32), (unsigned)id); }
            }
            continue;
        }
        if (!(a = c->actor)) { c->used = 0; continue; }
        carrier = AT(uint8_t *, a, A_CARRIER);
        if (carrier) {
            uint64_t id = c->id;
            if (carrier == player()) {   /* picked up by a path the hook does not see: it is ours now */
                copies_drop_id(id, a);
                watch_add(a);
                report_taken(id);
                mp_log("ground items: %u/%u picked up outside the pickup hook", (unsigned)(id >> 32), (unsigned)id);
            } else {                     /* carried off by something else here (a barn monster): gone */
                c->used = 0;
                report_gone(id);
            }
            continue;
        }
        if (!c->origin && tick_of(a) == RF4(GI_RVA_ItemRestTick)) AT(uint32_t, a, A_REST_TIMER) = REST_TIMER_FULL;
    }
}

static void scan_hand(void)
{
    uint8_t *p = player(), *h = p ? AT(uint8_t *, p, A_CARRIER) : NULL;
    if (h && (AT(uint32_t, h, A_STATUS) & SF_ITEM) && !copy_by_actor(h)) watch_add(h);
}

static void scan_watches(void)
{
    int i;
    uint8_t *p = player();
    for (i = 0; i < MAX_WATCH; i++) {
        Watch *w = &s_watch[i];
        uint8_t *a = w->actor, *carrier;
        if (!w->used) continue;
        if (!a || dying(a)) { w->used = 0; continue; }
        carrier = AT(uint8_t *, a, A_CARRIER);
        if (carrier && tick_of(a) != RF4(GI_RVA_ItemFlightTick)) {   /* in a hand (the thrower stays at +0x108 in flight) */
            if (carrier == p) { w->since = tick(); w->rest = 0; } else w->used = 0;
            continue;
        }
        if (resting(a)) {
            if (++w->rest >= REST_TICKS && can_share()) { w->used = 0; share(a); }
        } else {
            w->rest = 0;
            if (!w->canonical && tick() - w->since > WATCH_TTL) w->used = 0;
        }
    }
}

/* ---------------------------------------------------------------- items in flight
 * An item this player throws flies only on this PC: the other players saw nothing until the shared
 * copy appeared where it landed. The player's five throw calls of Item_ApplyThrowVelocity (+0xEA960,
 * pvp.c's throw_hook) report the item here (grounditems_on_throw); every tick of its flight
 * (task tick Projectile_TickPhysicsAndLanding +0xEB040) its x / y / height / depth go to the players
 * on this place (M_FLIGHT FLK_POS, unreliable; a guest's through the host, which relays to the guests
 * whose last GI_ENTER names that place), and when the tick changes (landed: the game snapped x/y to the
 * tile grid and installed the resting tick) or the actor goes (used up on a target, water, a wall)
 * FLK_END says so once (reliable). The item is also watched like the carried item (watch_add), so
 * where it comes to rest it is shared as before: one item, the thrower's.
 *
 * A watching PC draws each flight with an item actor of its own: Item_SpawnVisualTask (+0xE9A20) under
 * g_gameMainTask with the record word (the icon sprite, as the game draws a flying item), its task tick
 * a no-op (not Actor_ReleaseHeldEntityAsProjectile: no landing, no resting tick, no RNG), the anim-end
 * callback (+0x48) a no-op, the post-tick only the scene-node sync (no hit volumes: it touches
 * nobody, nobody can pick it up), the destroy wrapped. Its positions are buffered (flight_logic.h) and
 * played back on a fractional clock a few ticks (adaptive, as the player mirrors, DESIGN.md section 7
 * "Smoothing") behind the newest received one, interpolated between buffered samples: a late packet
 * changes the delay, not the drawn speed. A landed one lies at the landing spot until the shared ground copy
 * of that thrower's item with that id spawns within FL_MATCH_Q12 (run_pending: then it goes at once,
 * so the item is never there twice for longer than a tick) or FL_HOLD ticks pass; a gone one goes at
 * once. A scene, a fade or another place removes every visual. The pure rules are flight_logic.h
 * (tests/flight_test.c). */
typedef struct { uint8_t *actor; FlLeg leg; uint16_t word; int32_t last[4]; uint8_t used; } FlOut;   /* leg: fid, room, place, since */
static FlOut    s_flOut[FL_MAX];      /* thrower: this player's items in flight */
static uint16_t s_flSerial;
static FlWatch  s_flw;                /* watcher: the other players' items in flight, drawn here */
static int      s_flLogged;

#define A_Z            0x50       /* height (Q12, negative = up) */
#define A_DEPTH        0x60
#define A_PREV_POS     0x64       /* x, y, depth of the previous tick */
#define A_NODE         0x18
#define A_CB_ANIM_END  0x48       /* Item_SpawnVisualTask: Actor_ReleaseHeldEntityAsProjectile */
#define A_MISC_FLAGS   0x23C      /* bit 4: culled this frame */
#define T_FLAGS        0x20       /* Task_t: 0x100 kill */
#define T_POST         0x40
#define N_FLAGS        0x08       /* node bit 0: hidden */

/* the destroy wrapper (forget_actor): a followed item of this player is gone */
static void flight_forget(const uint8_t *a)
{
    int i;
    for (i = 0; i < FL_MAX; i++) if (s_flOut[i].used && s_flOut[i].actor == a) s_flOut[i].actor = NULL;
}

static void __fastcall fl_noop(void *actor) { (void)actor; }

static void __fastcall fl_post(void *actor)
{
    if (AT(uint32_t, actor, A_MISC_FLAGS) & 4) return;
    if (AT(void *, actor, A_NODE)) puppet_sync_node(actor, 1);   /* one blob shadow, as a flying item has */
}

static void __fastcall fl_destroy(void *actor, void *arg)
{
    int i;
    for (i = 0; i < FL_VIS_MAX; i++) if (s_flw.v[i].actor == actor) { s_flw.v[i].actor = NULL; s_flw.v[i].state = FLV_DEAD; }
    puppet_shadow_forget(actor);
    ((DestroyFn)RF4(GI_RVA_ItemDestroy))(actor, arg);
}

/* A visual-only item actor for a flight (NULL: none could be made; ids >= 0x454 have no icon). */
static uint8_t *fl_spawn(uint16_t word)
{
    uint8_t rec[32], *task, *a, *p = player();
    uint32_t *disc, discSave;
    uint16_t id = word & 0x7FF;
    if (!id || id >= 0x454 || !p || !RF4V(void *, RVA_g_gameMainTask)) return NULL;
    memset(rec, 0, sizeof rec);
    *(uint16_t *)rec = word;
    disc = (uint32_t *)RF4(GI_RVA_g_itemDiscoveredBitset) + (id >> 5);   /* ids 1025..1082 are marked discovered */
    discSave = *disc;
    task = (uint8_t *)((VisualFn)RF4(GI_RVA_Item_SpawnVisualTask))(RF4V(void *, RVA_g_gameMainTask), rec);
    *disc = discSave;
    if (!task) return NULL;
    a = AT(uint8_t *, task, TASK_WORK_BUFFER);
    if (!a || !AT(void *, a, A_NODE) || AT(void *, task, T_DESTROY) != RF4(GI_RVA_ItemDestroy)) {
        AT(uint32_t, task, T_FLAGS) |= 0x100;
        return NULL;
    }
    AT(void *, task, T_TICK)    = (void *)fl_noop;      /* non-NULL, or the scheduler skips pre/post too */
    AT(void *, task, T_POST)    = (void *)fl_post;
    AT(void *, task, T_DESTROY) = (void *)fl_destroy;
    AT(void *, a, A_CB_ANIM_END) = (void *)fl_noop;
    AT(uint16_t, a, A_ROOM_ID) = AT(uint16_t, p, A_ROOM_ID);
    return a;
}

static void fl_kill(uint8_t *a)
{
    uint8_t *task, *node;
    if (!a) return;
    if ((node = AT(uint8_t *, a, A_NODE)) != NULL) AT(uint32_t, node, N_FLAGS) |= 1;
    if ((task = AT(uint8_t *, a, 0)) != NULL) AT(uint32_t, task, T_FLAGS) |= 0x100;   /* fl_destroy runs in the destroy phase */
    puppet_shadow_forget(a);
}

/* every visual goes (destroy = 0: the world is gone, only forget) */
static void flight_clear(int destroy)
{
    int i;
    for (i = 0; i < FL_VIS_MAX; i++)
        if (s_flw.v[i].state != FLV_FREE) {
            if (destroy) fl_kill((uint8_t *)s_flw.v[i].actor);
            s_flw.v[i].actor = NULL;
            s_flw.v[i].state = FLV_FREE;
        }
    memset(s_flOut, 0, sizeof s_flOut);
}

/* a shared ground copy spawned here (run_pending): the landed visual of that item goes */
static void flight_copy_spawned(int owner, uint16_t word, int32_t x, int32_t y)
{
    int i = fl_on_copy(&s_flw, owner, word, x, y);
    if (i >= 0) { fl_kill((uint8_t *)s_flw.v[i].actor); s_flw.v[i].actor = NULL; s_flw.v[i].state = FLV_FREE; }
}

/* to the players on (room, place): the room the item flies in, not always the thrower's (mapjthrow) */
static void fl_send(int kind, const uint8_t *buf, int n, uint16_t room, uint32_t place)
{
    int len = (int)sizeof(MsgFlightHdr) + n * (int)sizeof(FlightRec), p;
    if (mp_is_host()) {
        for (p = 1; p < 4; p++)
            if (peer_on(p, room, place)) { if (kind == FLK_END) mp_ground_send(p, buf, len); else mp_ground_send_unreliable(p, buf, len); }
    } else if (mp_peer_synced(0)) {
        if (kind == FLK_END) mp_ground_send(0, buf, len); else mp_ground_send_unreliable(0, buf, len);
    }
}

static void furn_fly(int from, const FlightRec *r);
/* the records of one tick, as received (from, place checked by the caller) */
static void fl_take(int kind, int from, const FlightRec *r, int n, int32_t dx)
{
    int i;
    for (i = 0; i < n; i++) {
        FlightRec c = r[i];
        c.x += dx;
        if (c.furn) { if (kind == FLK_POS && !dx) furn_fly(from, &c); continue; }
        if (kind == FLK_POS) fl_on_pos(&s_flw, from, &c, tick());
        else fl_on_end(&s_flw, from, &c, tick());
    }
}

/* thrower: one tick of each followed item. An item is followed per leg (fl_leg_step), in the room its
 * actor is in (mapjthrow): it flies on where it was thrown when the thrower leaves that room, and an
 * item a map exit moved ends its leg there as gone (it vanished into the exit for the players there)
 * and goes on under a new flight id in the neighbouring room, where it falls at the exit's arrival
 * point for the players there (not followed into another maze room: its cell is unknown here). One
 * message per kind and (room, place). */
static void flight_send_tick(void)
{
    struct { FlightRec r; FlLeg g; uint8_t kind, sent; } q[FL_MAX];
    int i, j, n = 0;
    for (i = 0; i < FL_MAX; i++) {
        FlOut *o = &s_flOut[i];
        uint8_t *a = o->actor;
        int alive = a && !dying(a), st, more;
        uint16_t room = alive ? AT(uint16_t, a, A_ROOM_ID) : o->leg.room;
        uint16_t nextFid = (uint16_t)(s_flSerial + 1u);
        FlLeg was;
        if (!o->used) continue;
        if (!nextFid) nextFid = 1;
        if (alive && room == o->leg.room) {   /* (moved: the leg ends where it was last seen, before the exit) */
            o->last[0] = AT(int32_t, a, A_X); o->last[1] = AT(int32_t, a, A_Y);
            o->last[2] = AT(int32_t, a, A_Z); o->last[3] = AT(int32_t, a, A_DEPTH);
        }
        st = fl_leg_step(&o->leg, &was, alive, alive && tick_of(a) == RF4(GI_RVA_ItemFlightTick), tick(), room,
                         s_room, s_place, nextFid, &more);
        if (!s_haveRoom && alive && room != was.room) more = 0;   /* this PC's place is not known yet */
        memset(&q[n], 0, sizeof q[n]);
        q[n].r.fid = was.fid; q[n].r.word = o->word;
        q[n].r.x = o->last[0]; q[n].r.y = o->last[1]; q[n].r.z = o->last[2]; q[n].r.depth = o->last[3];
        q[n].r.gone = (uint8_t)(st == FLS_END_GONE);
        q[n].g = was;
        q[n].kind = (uint8_t)(st == FLS_POS ? FLK_POS : FLK_END);
        n++;
        if (alive && room != was.room) {
            if (more) {
                s_flSerial = nextFid;
                mp_log("ground items: thrown item %u went through a map exit from room %u to room %u", o->word & 0x7FF, was.room, room);
            } else mp_log("ground items: thrown item %u went from room %u to room %u; not followed there", o->word & 0x7FF, was.room, room);
        }
        if (!more) { o->used = 0; o->actor = NULL; }
    }
    if (!s_haveRoom) return;
    for (i = 0; i < n; i++) {
        struct { MsgFlightHdr h; FlightRec r[FL_MAX]; } m;
        int k = 0;
        if (q[i].sent) continue;
        for (j = i; j < n; j++)
            if (!q[j].sent && q[j].kind == q[i].kind && q[j].g.room == q[i].g.room && q[j].g.place == q[i].g.place) { m.r[k++] = q[j].r; q[j].sent = 1; }
        memset(&m.h, 0, sizeof m.h);
        m.h.type = M_FLIGHT; m.h.kind = q[i].kind; m.h.from = (uint8_t)s_me; m.h.n = (uint8_t)k;
        m.h.room = q[i].g.room; m.h.ver = FL_VER; m.h.place = q[i].g.place;
        if (s_echo) {   /* drawn here too, 32 units to the right (a position only on this place, as a watcher would) */
            if (q[i].kind == FLK_END || (q[i].g.room == s_room && q[i].g.place == s_place)) fl_take(q[i].kind, s_me, m.r, k, ECHO_DX);
        } else fl_send(q[i].kind, (const uint8_t *)&m, k, q[i].g.room, q[i].g.place);
    }
}

/* watcher: spawn, place and remove the visuals */
static void flight_draw_tick(void)
{
    int i, show = s_settled && field_ok() && !in_scene() && !menu_up();
    uint8_t *p = player();
    fl_tick(&s_flw, tick());
    for (i = 0; i < FL_VIS_MAX; i++) {
        FlVis *e = &s_flw.v[i];
        uint8_t *a;
        int32_t q[4];
        if (e->state == FLV_FREE) continue;
        if (e->state == FLV_DEAD || !show) {
            fl_kill((uint8_t *)e->actor);
            e->actor = NULL;
            e->state = FLV_FREE;
            continue;
        }
        if (!e->actor) {
            if (e->state != FLV_FLYING || !(e->actor = fl_spawn(e->word))) {   /* nothing to draw: not again for this flight */
                fl_note_ended(&s_flw, e->from, e->fid);
                e->state = FLV_FREE;
                continue;
            }
            if (!s_flLogged) { s_flLogged = 1; mp_log("ground items: drawing player %d's thrown item %u in flight", e->from + 1, e->word & 0x7FF); }
        }
        a = (uint8_t *)e->actor;
        fl_render(e, q);
        memcpy(a + A_PREV_POS, a + A_X, 12);
        AT(int32_t, a, A_X) = q[0];
        AT(int32_t, a, A_Y) = q[1];
        AT(int32_t, a, A_Z) = q[2];
        AT(int32_t, a, A_DEPTH) = q[3];
        if (p) AT(uint16_t, a, A_ROOM_ID) = AT(uint16_t, p, A_ROOM_ID);
    }
}

static void flight_on_message(int peer, const uint8_t *msg, int len)
{
    const MsgFlightHdr *h = (const MsgFlightHdr *)msg;
    const FlightRec *r = (const FlightRec *)(h + 1);
    int n, from, p;
    if (!s_ok || len < (int)sizeof *h || h->ver != FL_VER || (h->kind != FLK_POS && h->kind != FLK_END)) return;
    n = h->n;
    if (n < 1 || n > FL_MAX || len < (int)sizeof *h + n * (int)sizeof *r) return;
    len = (int)sizeof *h + n * (int)sizeof *r;
    if (mp_is_host()) {
        if (peer < 1 || peer > 3 || !mp_peer_synced(peer) || h->from != peer) return;
        from = peer;
        for (p = 1; p < 4; p++)   /* to the other guests on that place, on the channel it came on */
            if (p != peer && peer_on(p, h->room, h->place)) {
                if (h->kind == FLK_END) mp_ground_send(p, msg, len); else mp_ground_send_unreliable(p, msg, len);
            }
    } else {
        if (peer != 0) return;
        from = h->from;
        if (from < 0 || from > 3 || from == s_me) return;
    }
    if (!s_active) return;
    if (h->kind == FLK_POS && (!s_settled || h->room != s_room || h->place != s_place)) return;
    fl_take(h->kind, from, r, n, 0);   /* an end is noted anywhere: a late position must not bring it back */
}

/* pvp.c's throw_hook, after Item_ApplyThrowVelocity: this player threw `item` */
void grounditems_on_throw(void *item)
{
    uint8_t *a = (uint8_t *)item, *p = player();
    int i, f = -1;
    if (!live() || !a || !p || !s_active) return;
    if (!(AT(uint32_t, a, A_STATUS) & SF_ITEM) || AT(uint8_t *, a, A_CARRIER) != p || tick_of(a) != RF4(GI_RVA_ItemFlightTick)) return;
    if (!(AT(uint16_t, a, A_RECORD) & 0x7FF) || !hook_destroy(a)) return;
    watch_add(a);   /* where it rests it is shared, like the carried item (also a Golden Bullet's extra four) */
    if (!s_haveRoom || AT(uint16_t, a, A_ROOM_ID) != s_room) return;   /* its place is not known yet: only shared where it rests */
    for (i = 0; i < FL_MAX; i++) {
        if (s_flOut[i].used && s_flOut[i].actor == a) return;
        if (!s_flOut[i].used && f < 0) f = i;
    }
    if (f < 0) return;
    memset(&s_flOut[f], 0, sizeof s_flOut[f]);
    if (!++s_flSerial) ++s_flSerial;
    s_flOut[f].used = 1;
    s_flOut[f].actor = a;
    s_flOut[f].leg.fid = s_flSerial;
    s_flOut[f].leg.room = AT(uint16_t, a, A_ROOM_ID);
    s_flOut[f].leg.place = s_place;
    s_flOut[f].leg.since = tick();
    s_flOut[f].word = AT(uint16_t, a, A_RECORD);
    mp_log("ground items: threw item %u; its flight is shown to the others", s_flOut[f].word & 0x7FF);
}

static void flight_tick(void)
{
    flight_send_tick();
    flight_draw_tick();
}

/* ---------------------------------------------------------------- carried furniture
 * Placed furniture is one record per registry slot (g_mapEntityRegistry +0xE95D60, 64 x 8 B, the
 * synced entity_registry region; world.c keeps each PC's "furniture" actors in step with it). Its
 * actor (TileObject_SpawnFurnitureVisualTask +0x191670: task name "furniture" +0x4E5528, slot at
 * +560, tick +0x191A60 that writes the record's x/y every frame) is lifted from its own menu: script
 * op 589 PickUpHostObject (Script_VMOp_PlayerPickupSceneObject1Tile +0x21AF80) calls
 * Player_PickUpOrCarry(player, object) at +0x21AFEC. While carried its tick is the carry tick, so the
 * record keeps the old spot, and every other PC left its own actor standing there, liftable again.
 *
 * Now (only while the world is shared):
 *   - the lift goes through the host (furn_pick_hook on +0x21AFEC): the host decides its own press at
 *     once and a guest's with GI_FURN_CLAIM / GI_FURN_GRANT (first claim wins; the guest lifts it
 *     from its tick once granted, under the same gates as a granted item pickup);
 *   - the host keeps who holds each slot and tells every player (GI_FURN_HELD: owner = holder, 0xFF
 *     free), also in its answer to every GI_ENTER, so a player who arrives later knows;
 *   - every other PC parks its actor of that slot (task tick a no-op, so it writes no record and
 *     runs no landing; post-tick only the node sync, so it has no hit volumes and offers no menu) and
 *     draws it in the holder's puppet's hands (the hand midpoint of the puppet's signal slot, 8 units
 *     up, as CarriedItem_TickSpriteFollowCarrier places a carried object); hidden while that puppet is
 *     not here; a thrown one is drawn where the holder's PC has it in flight (M_FLIGHT records with
 *     `furn` set);
 *   - the holder's PC follows its actor after the carry ends (put down or thrown): once the actor's
 *     tick is the furniture tick again for 2 ticks (it has written the record), GI_FURN_DOWN {room,
 *     x, y} goes to the host, which frees the slot and tells everyone (GI_FURN_HELD free + spot);
 *     each PC moves its parked actor there and gives it its ticks back (another room: removed; the
 *     synced record decides there, world.c). A holder that leaves frees its slots.
 * The record stays one slot, so the furniture can be neither duplicated nor lost; the arbitration only
 * decides who may lift it.
 *
 * The walk that finds the actors to park (furn_park_tick) visits every child of g_gameMainTask, and not
 * every child is an actor: the NPC streaming controller "g_char" (NpcStreamingController_TaskInit
 * +0xAD050, a child of g_gameMainTask) has a 72-byte work buffer whose first two dwords are 1536, so
 * reading work +0 as the task pointer and that as the name faulted (address 0x60000000600). Until
 * 2026-10-22 that fault came on the first tick a piece was held by another player, on every PC but the
 * holder's: GUARDED switched ground items off for the session, nothing was parked (the Lumber Box stayed
 * where it stood there and could be lifted again), and every later item went unshared. The walk now
 * compares the task's own name first (task +0, as world.c's find_furniture) and requires work +0 = the
 * task; furn_tick also runs inside its own fault fence, which turns only carried furniture off. */
#define GI_RVA_PickUpHostObjectSite 0x21AFEC   /* E8 Player_PickUpOrCarry in Script_VMOp_PlayerPickupSceneObject1Tile (op 589) */
#define GI_RVA_str_furniture        0x4E5528   /* "furniture": the furniture actor's task name */
#define GI_RVA_FurnitureTick        0x191A60   /* the furniture actor's resting tick (writes its record) */
#define GI_RVA_SceneActionTable     0x4DB790   /* g_sceneActionHandlerTable: 702 x handler(ctx, vm) */
#define GI_OP_BREAK_FURNITURE       590
#define GI_RVA_Op_BreakFurniture    0x21B000   /* Script_VMOp_DropQuestBoxItems1022And1023AndDestroy: op 590 BreakFurniture (ctx +32 = the piece) */
#define FURN_SLOTS      64
#define FURN_SLOT_OFF   560        /* u16 registry slot */
#define FURN_PARK_MAX   8
#define FURN_REST_TICKS 2
#define FURN_FOLLOW_TTL 600
#define FURN_GRANT_WAIT 120        /* the menu closes first */
#define FURN_RANGE      (64 << 12)
#define A_SIGNAL_SLOT   0x250
#define A_CTRL_FLAGS    568        /* u32: bit 4 hides the node (Actor_SyncSceneNodeTransformAndAnim); the furniture tick sets 0x24 during a scene, clears it outside */
#define GI_RVA_Actor_DestroyAndFreeResources 0x9EDC0   /* Actor_AllocTask's default task +0x50 (fallback) */
#define FURN_FREE       0xFF

static uint8_t s_fHolder[FURN_SLOTS];  /* who holds each slot (host: decides; guest: as told), FURN_FREE */
static struct { int32_t x, y; uint16_t room; uint8_t valid; } s_fDown[FURN_SLOTS];   /* where it was put down */
static struct { int32_t p[4]; uint32_t at; } s_fFly[FURN_SLOTS];                      /* thrown: the holder's in-flight spot */
static struct { int active, granted, slot; uint8_t *actor; uint32_t sentAt, grantedAt; } s_fClaim;   /* guest */
static struct { uint8_t *actor; int slot, following, rest; uint32_t since; } s_fMine;               /* my carried one */
/* x/y: where it stood; destroy: its own task +0x50 (item 373 has another one); forgot: no longer parked
 * (dying, or forgotten with the world) but its destroy still comes through furn_destroy */
static struct { uint8_t *actor; int slot; void *tick, *post; DestroyFn destroy; int32_t x, y; uint8_t forgot; } s_fPark[FURN_PARK_MAX];
static int s_fOk, s_fFault;

static int furn_slot(const uint8_t *a)
{
    uint8_t *t;
    int k;
    if (!s_fOk || s_fFault || !a || !(t = AT(uint8_t *, a, 0)) || AT(const char *, t, 0) != (const char *)RF4(GI_RVA_str_furniture)) return -1;
    k = AT(uint16_t, a, FURN_SLOT_OFF);
    return k < FURN_SLOTS ? k : -1;
}

static void furn_msg(MsgGround *m, int kind, int slot)
{
    msg_init(m, kind, 0);
    m->serial = (uint32_t)slot;
    m->owner = FURN_FREE;
}

/* host: tell every synced guest who holds the slot now (free: with the spot it was put down) */
static void furn_announce(int slot)
{
    MsgGround m;
    int p;
    furn_msg(&m, GI_FURN_HELD, slot);
    m.from = 0;
    m.owner = s_fHolder[slot];
    if (s_fDown[slot].valid) { m.room = s_fDown[slot].room; m.x = s_fDown[slot].x; m.y = s_fDown[slot].y; m.arg = 1; }
    for (p = 1; p < 4; p++) if (mp_peer_synced(p)) mp_ground_send(p, &m, sizeof m);
}

/* host: p (0 = the host) holds the slot now; 1 = taken, 0 = someone else holds it */
static int furn_take(int p, int slot)
{
    if (s_fHolder[slot] != FURN_FREE && s_fHolder[slot] != p) return 0;
    if (s_fHolder[slot] == p) return 1;
    s_fHolder[slot] = (uint8_t)p;
    s_fDown[slot].valid = 0;
    furn_announce(slot);
    mp_log("ground items: player %d lifts furniture slot %d", p + 1, slot);
    return 1;
}

/* host: the holder put it down (or never lifted it) */
static void furn_free(int p, int slot, const MsgGround *spot)
{
    if (s_fHolder[slot] != p) return;
    s_fHolder[slot] = FURN_FREE;
    s_fDown[slot].valid = 0;
    if (spot && spot->arg) { s_fDown[slot].room = spot->room; s_fDown[slot].x = spot->x; s_fDown[slot].y = spot->y; s_fDown[slot].valid = 1; }
    furn_announce(slot);
    mp_log("ground items: furniture slot %d free again%s", slot, s_fDown[slot].valid ? " (put down)" : "");
}

/* this player's carry ended: the spot goes to the host */
static void furn_report_down(int slot, const uint8_t *a)
{
    MsgGround m;
    furn_msg(&m, GI_FURN_DOWN, slot);
    if (a) { m.arg = 1; m.room = AT(uint16_t, a, A_ROOM_ID); m.x = AT(int32_t, a, A_X); m.y = AT(int32_t, a, A_Y); }
    if (mp_is_host()) furn_free(0, slot, &m);
    else if (mp_peer_synced(0)) mp_ground_send(0, &m, sizeof m);
}

/* ---- parking the actors of slots another player holds */

static void __fastcall furn_noop(void *actor) { (void)actor; }

static int park_of(const uint8_t *a)
{
    int i;
    for (i = 0; i < FURN_PARK_MAX; i++) if (a && s_fPark[i].actor == a && !s_fPark[i].forgot) return i;
    return -1;
}

static int park_entry_of(const uint8_t *a)   /* parked or forgotten: whose destroy is furn_destroy */
{
    int i;
    for (i = 0; i < FURN_PARK_MAX; i++) if (a && s_fPark[i].actor == a) return i;
    return -1;
}

int puppet_slot_of_player(int player);   /* mp.c */

static void __fastcall furn_post(void *actor)
{
    uint8_t *a = (uint8_t *)actor, *node = AT(uint8_t *, a, A_NODE), *pp = NULL, *slot = NULL;
    int i = park_of(a), k = i >= 0 ? s_fPark[i].slot : -1, h = k >= 0 ? s_fHolder[k] : FURN_FREE, show = 0;
    if (k >= 0 && tick() - s_fFly[k].at < 10) {   /* thrown: where the holder's PC has it */
        AT(int32_t, a, A_X) = s_fFly[k].p[0]; AT(int32_t, a, A_Y) = s_fFly[k].p[1];
        AT(int32_t, a, A_Z) = s_fFly[k].p[2]; AT(int32_t, a, A_DEPTH) = s_fFly[k].p[3];
        show = 1;
    } else if (h != FURN_FREE && (pp = (uint8_t *)puppet_actor(puppet_slot_of_player(h))) != NULL) {
        AT(int32_t, a, A_X) = AT(int32_t, pp, A_X); AT(int32_t, a, A_Y) = AT(int32_t, pp, A_Y);
        AT(int32_t, a, A_DEPTH) = AT(int32_t, pp, A_DEPTH);
        AT(int32_t, a, A_Z) = 0;
        slot = AT(uint8_t *, pp, A_SIGNAL_SLOT);
        show = AT(uint8_t *, pp, A_NODE) && !(AT(uint32_t, AT(uint8_t *, pp, A_NODE), N_FLAGS) & 1);
    }
    if (!node) return;
    {   /* the furniture tick no longer runs: its scene rule for +568 (0x24 during a scene, cleared outside) */
        uint8_t *sc = RF4V(uint8_t *, RVA_g_currentScene);
        if (sc && sc[4]) AT(uint32_t, a, A_CTRL_FLAGS) |= 0x24u;
        else AT(uint32_t, a, A_CTRL_FLAGS) &= ~0x24u;
    }
    puppet_sync_node(a, 0);
    if (slot) {   /* the carried pose: the midpoint of the R hand (+100) and L hand (+52) translations, 8 up */
        AT(float, node, 80) = (AT(float, slot, 100) + AT(float, slot, 52)) * 0.5f;
        AT(float, node, 84) = (AT(float, slot, 104) + AT(float, slot, 56)) * 0.5f - 8.0f;
        AT(float, node, 88) = (AT(float, slot, 108) + AT(float, slot, 60)) * 0.5f;
    }
    if (!show) AT(uint32_t, node, N_FLAGS) |= 1;   /* the holder is not here */
}

static void __fastcall furn_destroy(void *actor, void *arg)
{
    int i = park_entry_of((uint8_t *)actor);
    DestroyFn orig = (DestroyFn)RF4(GI_RVA_Actor_DestroyAndFreeResources);
    if (i >= 0) {
        if (s_fPark[i].destroy) orig = s_fPark[i].destroy;
        memset(&s_fPark[i], 0, sizeof s_fPark[i]);
    }
    if (s_fMine.actor == actor) s_fMine.actor = NULL;
    if (s_fClaim.actor == actor) s_fClaim.actor = NULL;
    puppet_shadow_forget(actor);
    orig(actor, arg);
}

static void park(uint8_t *a, int slot)
{
    uint8_t *t = AT(uint8_t *, a, 0);
    int i, f = -1;
    if (!t || park_of(a) >= 0 || dying(a)) return;
    if (park_entry_of(a) >= 0 || !AT(DestroyFn, t, T_DESTROY) || AT(DestroyFn, t, T_DESTROY) == (DestroyFn)furn_destroy) return;
    for (i = 0; i < FURN_PARK_MAX && f < 0; i++) if (!s_fPark[i].actor) f = i;
    if (f < 0) return;
    s_fPark[f].actor = a;
    s_fPark[f].slot = slot;
    s_fPark[f].destroy = AT(DestroyFn, t, T_DESTROY);
    s_fPark[f].forgot = 0;
    s_fPark[f].tick = AT(void *, t, T_TICK);
    s_fPark[f].post = AT(void *, t, T_POST);
    s_fPark[f].x = AT(int32_t, a, A_X);
    s_fPark[f].y = AT(int32_t, a, A_Y);
    AT(void *, t, T_TICK) = (void *)furn_noop;   /* non-NULL, or the scheduler skips pre/post too */
    AT(void *, t, T_POST) = (void *)furn_post;
    AT(void *, t, T_DESTROY) = (void *)furn_destroy;
    mp_log("ground items: furniture slot %d is carried by player %d; drawn in those hands here", slot, s_fHolder[slot] + 1);
}

/* back in play: at the spot it was put down (in this room), else removed; nothing known: where it stood */
static void unpark(int i)
{
    uint8_t *a = s_fPark[i].actor, *t, *node;
    int k = s_fPark[i].slot;
    if (!a || s_fPark[i].forgot) return;
    if (!(t = AT(uint8_t *, a, 0))) { memset(&s_fPark[i], 0, sizeof s_fPark[i]); return; }
    if (dying(a)) { s_fPark[i].forgot = 1; return; }   /* its destroy (furn_destroy) clears the entry */
    if (AT(void *, t, T_TICK) == (void *)furn_noop) AT(void *, t, T_TICK) = s_fPark[i].tick;
    if (AT(void *, t, T_POST) == (void *)furn_post) AT(void *, t, T_POST) = s_fPark[i].post;
    if (AT(void *, t, T_DESTROY) == (void *)furn_destroy) AT(void *, t, T_DESTROY) = (void *)s_fPark[i].destroy;
    s_fPark[i].actor = NULL;
    AT(int32_t, a, A_Z) = 0;
    if ((node = AT(uint8_t *, a, A_NODE)) != NULL) AT(uint32_t, node, N_FLAGS) &= ~1u;
    if (s_fDown[k].valid) {
        if (s_fDown[k].room != AT(uint16_t, a, A_ROOM_ID)) {   /* put down in another room: not here (its tick would write this room back) */
            kill_actor(a);
            return;
        }
        AT(int32_t, a, A_X) = s_fDown[k].x;
        AT(int32_t, a, A_Y) = s_fDown[k].y;
    } else {
        AT(int32_t, a, A_X) = s_fPark[i].x;
        AT(int32_t, a, A_Y) = s_fPark[i].y;
    }
}

static void furn_park_tick(void)
{
    uint8_t *root = RF4V(uint8_t *, RVA_g_gameMainTask), *first, *t, *mine = NULL, *p = player();
    int i, any = 0, guard = 0;
    for (i = 0; i < FURN_PARK_MAX; i++)
        if (s_fPark[i].actor && !s_fPark[i].forgot) {
            int h = s_fHolder[s_fPark[i].slot];
            if (h == FURN_FREE || h == s_me) unpark(i);
        }
    for (i = 0; i < FURN_SLOTS; i++) if (s_fHolder[i] != FURN_FREE && s_fHolder[i] != s_me) any = 1;
    if (!any || !root || !(first = AT(uint8_t *, root, TASK_FIRST_CHILD))) return;
    if (p) mine = AT(uint8_t *, p, A_CARRIER);
    t = first;
    do {   /* the task's own name first: not every child is an actor (g_char's work +0 is two dwords 1536) */
        uint8_t *a = furn_task_actor(t, (const char *)RF4(GI_RVA_str_furniture));
        int k = a ? furn_slot(a) : -1;
        if (k >= 0 && a != mine && s_fHolder[k] != FURN_FREE && s_fHolder[k] != s_me) park(a, k);
        t = AT(uint8_t *, t, TASK_CHILD_NEXT);
    } while (t && t != first && ++guard < 8192);
}

static void furn_unpark_all(int restore)
{
    int i;
    for (i = 0; i < FURN_PARK_MAX; i++)
        if (s_fPark[i].actor && !s_fPark[i].forgot) {
            if (restore) { s_fDown[s_fPark[i].slot].valid = 0; unpark(i); }
            else s_fPark[i].forgot = 1;   /* with the world: not touched again, its destroy still comes here */
        }
}

/* ---- the lift */

static void furn_lift(uint8_t *a)
{
    AT(int32_t, a, 136) = 4096;   /* what op 589 sets before its call */
    AT(int32_t, a, 140) = 4096;
    ((PickFn)RF4(GI_RVA_Player_PickUpOrCarry))(player(), a);
}

/* E8 at +0x21AFEC (op 589 PickUpHostObject): the furniture menu's "pick up" */
static void __fastcall furn_pick_hook(void *pl, void *target)
{
    PickFn orig = (PickFn)RF4(GI_RVA_Player_PickUpOrCarry);
    int k, h;
    if (!s_ok || tick() - s_lastTick > 2 || !pl || pl != (void *)player() || (k = furn_slot((uint8_t *)target)) < 0
        || !(s_active || s_paused)) { orig(pl, target); return; }
    h = s_fHolder[k];
    if (h != FURN_FREE && h != s_me) { hud_toast("Someone else is carrying that"); return; }
    if (mp_is_host()) {
        orig(pl, target);
        if (AT(uint8_t *, pl, A_CARRIER) == (uint8_t *)target && furn_take(0, k)) { s_fMine.actor = (uint8_t *)target; s_fMine.slot = k; s_fMine.following = 0; }
        return;
    }
    if (!s_active) { hud_toast("Reconnecting to the host - try again in a moment"); return; }
    if (s_fClaim.active) return;
    memset(&s_fClaim, 0, sizeof s_fClaim);
    s_fClaim.active = 1;
    s_fClaim.slot = k;
    s_fClaim.actor = (uint8_t *)target;
    s_fClaim.sentAt = tick();
    {
        MsgGround m;
        furn_msg(&m, GI_FURN_CLAIM, k);
        mp_ground_send(0, &m, sizeof m);
    }
}

/* op 590 BreakFurniture (the furniture menu's "Break it": puff, one Lumber and one Material Stone, the
 * registry record cleared, the actor destroyed). A piece another player carries is not broken here: its
 * actor is parked on this PC, so only a menu opened before the lift reaches this ("Someone else is
 * carrying that"). The two drops are shared drop sites (s_dropSite), so the materials exist once. */
typedef char (__fastcall *ScriptOpFn)(void *ctx, void *vm);
static char __fastcall furn_break_hook(void *ctx, void *vm)
{
    uint8_t *obj;
    int k, h;
    __try {
        obj = ctx ? AT(uint8_t *, ctx, 32) : NULL;
        if (s_ok && (s_active || s_paused) && obj && (k = furn_slot(obj)) >= 0
            && (((h = s_fHolder[k]) != FURN_FREE && h != s_me) || park_of(obj) >= 0)) {
            hud_toast("Someone else is carrying that");
            mp_log("ground items: furniture slot %d is carried by player %d; not broken here", k, s_fHolder[k] + 1);
            return 0;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return ((ScriptOpFn)RF4(GI_RVA_Op_BreakFurniture))(ctx, vm);
}

/* guest: a granted lift, from the tick once the menu has closed */
static void furn_claim_tick(void)
{
    uint8_t *a = s_fClaim.actor, *p = player(), *pt, *stats, *inner;
    void *tk;
    int ok = 0;
    if (!s_fClaim.active) return;
    if (!s_fClaim.granted) { if (tick() - s_fClaim.sentAt > REPLY_WAIT) s_fClaim.active = 0; return; }
    if (a && p && !dying(a) && furn_slot(a) == s_fClaim.slot && park_of(a) < 0 && tick_of(a) == RF4(GI_RVA_FurnitureTick)
        && field_ok() && !in_scene() && (pt = AT(uint8_t *, p, 0)) != NULL
        && !(AT(uint32_t, p, A_STATUS) & SF_RIDING) && (stats = AT(uint8_t *, p, ACTOR_STATS)) != NULL
        && (inner = AT(uint8_t *, p, ACTOR_INNER)) != NULL && AT(uint16_t, stats, STATS_HELD) != 1108   /* not carrying another object */
        && !(AT(uint32_t, inner, INNER_ACTION) & 0x108) && !inner[INNER_COOLDOWN]) {
        int32_t dx = AT(int32_t, a, A_X) - AT(int32_t, p, A_X), dy = AT(int32_t, a, A_Y) - AT(int32_t, p, A_Y);
        tk = AT(void *, pt, T_TICK);
        ok = (tk == RF4(GI_RVA_Player_TickIdle) || tk == RF4(GI_RVA_Player_TickMovementStep) || tk == RF4(GI_RVA_Player_TickHoldingItem))
            && dx >= -FURN_RANGE && dx <= FURN_RANGE && dy >= -FURN_RANGE && dy <= FURN_RANGE;
    }
    if (ok) {
        int k = s_fClaim.slot;
        s_fClaim.active = 0;
        furn_lift(a);
        if (AT(uint8_t *, p, A_CARRIER) == a) {
            s_fMine.actor = a; s_fMine.slot = k; s_fMine.following = 0;
            mp_log("ground items: lifted furniture slot %d", k);
        } else furn_report_down(k, NULL);
    } else if (tick() - s_fClaim.grantedAt > FURN_GRANT_WAIT) {
        furn_report_down(s_fClaim.slot, NULL);
        s_fClaim.active = 0;
        mp_log("ground items: granted lift of furniture slot %d not possible any more; released", s_fClaim.slot);
    }
}

/* this player's carried furniture: noticed however it was lifted, followed after the carry until it rests */
static void furn_mine_tick(void)
{
    uint8_t *p = player(), *held = p ? AT(uint8_t *, p, A_CARRIER) : NULL, *a;
    int k = held ? furn_slot(held) : -1;
    if (k >= 0 && held != s_fMine.actor) {   /* lifted by a path the hook did not see: claim it now */
        if (s_fMine.actor && s_fMine.following) furn_report_down(s_fMine.slot, s_fMine.actor);
        s_fMine.actor = held; s_fMine.slot = k; s_fMine.following = 0;
        if (s_fHolder[k] != s_me) {
            if (mp_is_host()) furn_take(0, k);
            else if (mp_peer_synced(0)) { MsgGround m; furn_msg(&m, GI_FURN_CLAIM, k); m.arg = 1; mp_ground_send(0, &m, sizeof m); }
        }
    }
    if (!(a = s_fMine.actor)) {
        if (s_fMine.slot >= 0 && s_fMine.following) { furn_report_down(s_fMine.slot, NULL); s_fMine.following = 0; }
        s_fMine.slot = -1;
        return;
    }
    if (held == a) return;
    if (!s_fMine.following) { s_fMine.following = 1; s_fMine.rest = 0; s_fMine.since = tick(); }
    if (dying(a)) { furn_report_down(s_fMine.slot, NULL); s_fMine.actor = NULL; s_fMine.slot = -1; return; }
    if (tick_of(a) == RF4(GI_RVA_FurnitureTick)) {
        if (++s_fMine.rest >= FURN_REST_TICKS || tick() - s_fMine.since > FURN_FOLLOW_TTL) {
            furn_report_down(s_fMine.slot, a);
            mp_log("ground items: furniture slot %d put down at (%d, %d) room %u", s_fMine.slot, AT(int32_t, a, A_X) >> 12,
                   AT(int32_t, a, A_Y) >> 12, AT(uint16_t, a, A_ROOM_ID));
            s_fMine.actor = NULL; s_fMine.slot = -1;
        }
        return;
    }
    s_fMine.rest = 0;
    if (tick() - s_fMine.since > FURN_FOLLOW_TTL) { furn_report_down(s_fMine.slot, a); s_fMine.actor = NULL; s_fMine.slot = -1; return; }
    if (tick_of(a) == RF4(GI_RVA_ItemFlightTick) && s_haveRoom) {   /* thrown: its flight to the others */
        struct { MsgFlightHdr h; FlightRec r[1]; } f;
        uint16_t room = AT(uint16_t, a, A_ROOM_ID);
        uint32_t place;
        /* to the players in the room it flies in (a map exit moves a thrown piece too, flight_logic.h):
         * the old room's parked copies stop where it went into the exit, and GI_FURN_DOWN names the new room */
        if (!fl_item_place(room, s_room, s_place, &place)) return;
        memset(&f, 0, sizeof f);
        f.h.type = M_FLIGHT; f.h.kind = FLK_POS; f.h.from = (uint8_t)s_me; f.h.n = 1;
        f.h.room = room; f.h.ver = FL_VER; f.h.place = place;
        f.r[0].fid = (uint16_t)s_fMine.slot; f.r[0].furn = 1;
        f.r[0].x = AT(int32_t, a, A_X); f.r[0].y = AT(int32_t, a, A_Y);
        f.r[0].z = AT(int32_t, a, A_Z); f.r[0].depth = AT(int32_t, a, A_DEPTH);
        fl_send(FLK_POS, (const uint8_t *)&f, 1, room, place);
    }
}

/* a thrown piece's spot from the holder's PC (flight_on_message) */
static void furn_fly(int from, const FlightRec *r)
{
    int k = r->fid;
    if (k >= FURN_SLOTS || s_fHolder[k] != from) return;
    s_fFly[k].p[0] = r->x; s_fFly[k].p[1] = r->y; s_fFly[k].p[2] = r->z; s_fFly[k].p[3] = r->depth;
    s_fFly[k].at = tick();
}

static void furn_tick(void)
{
    if (!s_fOk || s_fFault) return;
    __try {
        furn_mine_tick();
        if (!mp_is_host()) furn_claim_tick();
        furn_park_tick();
    } __except (mp_fault_filter(GetExceptionInformation(), "ground items", "carried furniture", "furniture lifts stay local from now on")) {
        s_fFault = 1;   /* only carried furniture goes off; the ground items keep running */
        __try { furn_unpark_all(1); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
}

/* host: every held slot to a guest that just entered a place (it may have spawned actors for them) */
static void furn_send_all(int p)
{
    int k;
    for (k = 0; k < FURN_SLOTS; k++)
        if (s_fHolder[k] != FURN_FREE) {
            MsgGround m;
            furn_msg(&m, GI_FURN_HELD, k);
            m.from = 0; m.owner = s_fHolder[k];
            mp_ground_send(p, &m, sizeof m);
        }
}

static void furn_on_message(int peer, const MsgGround *m)
{
    int k = (int)m->serial;
    if (k < 0 || k >= FURN_SLOTS) return;
    if (mp_is_host()) {
        MsgGround r;
        if (peer < 1 || peer > 3 || !mp_peer_synced(peer)) return;
        switch (m->kind) {
        case GI_FURN_CLAIM:
            if (m->arg && s_fHolder[k] != FURN_FREE && s_fHolder[k] != peer)
                mp_log("ground items: player %d lifted furniture slot %d that player %d holds (the record stays one; the later put-down wins)",
                       peer + 1, k, s_fHolder[k] + 1);
            furn_msg(&r, GI_FURN_GRANT, k);
            r.from = 0;
            r.arg = (uint8_t)furn_take(peer, k);
            if (!m->arg) mp_ground_send(peer, &r, sizeof r);   /* arg 1: lifted already, no answer needed */
            break;
        case GI_FURN_DOWN:
            furn_free(peer, k, m);
            break;
        }
        return;
    }
    if (peer != 0) return;
    switch (m->kind) {
    case GI_FURN_GRANT:
        if (!s_fClaim.active || s_fClaim.granted || s_fClaim.slot != k) break;
        if (m->arg) { s_fClaim.granted = 1; s_fClaim.grantedAt = tick(); }
        else { s_fClaim.active = 0; hud_toast("Someone else is carrying that"); }
        break;
    case GI_FURN_HELD:
        s_fHolder[k] = m->owner;
        s_fDown[k].valid = 0;
        if (m->owner == FURN_FREE && m->arg) { s_fDown[k].room = m->room; s_fDown[k].x = m->x; s_fDown[k].y = m->y; s_fDown[k].valid = 1; }
        break;
    }
}

/* host: a guest left the session or reloaded: what it held is free (the synced record says where) */
static void furn_player_left(int peer)
{
    int k;
    for (k = 0; k < FURN_SLOTS; k++) if (s_fHolder[k] == peer) furn_free(peer, k, NULL);
}

static void furn_clear(int restore)
{
    furn_unpark_all(restore);
    memset(s_fHolder, FURN_FREE, sizeof s_fHolder);
    memset(s_fDown, 0, sizeof s_fDown);
    memset(s_fFly, 0, sizeof s_fFly);
    memset(&s_fClaim, 0, sizeof s_fClaim);
    memset(&s_fMine, 0, sizeof s_fMine);
    s_fMine.slot = -1;
}


static uint8_t *spawn_copy(const MsgGround *m, int32_t dx)
{
    uint8_t rec[32], *task, *a;
    uint32_t *disc, discSave;
    uint64_t rng;
    uint16_t id = *(const uint16_t *)m->item & 0x7FF;
    if (!id || *(const uint16_t *)m->item < 0x800) return NULL;   /* no item or count 0 */
    if (id >= NG_ITEM_IDS) return NULL;   /* secgame: the item tables (and the 160-byte discovered bitset below) end there */
    memset(rec, 0, sizeof rec);
    memcpy(rec, m->item, sizeof m->item);
    disc = (uint32_t *)RF4(GI_RVA_g_itemDiscoveredBitset) + (id >> 5);
    discSave = *disc;
    rng = RF4V(uint64_t, GI_RVA_g_mmixRandomState);
    task = (uint8_t *)((DropFn)RF4(GI_RVA_ItemDrop_SpawnInWorld))(rec, m->x + dx, m->y, 1);
    RF4V(uint64_t, GI_RVA_g_mmixRandomState) = rng;
    *disc = discSave;
    if (!task || !(a = AT(uint8_t *, task, TASK_WORK_BUFFER))) return NULL;
    if (!hook_destroy(a)) { kill_actor(a); return NULL; }
    return a;
}

static void run_pending(void)
{
    int i, n = 0;
    if (in_scene() || menu_up()) return;   /* spawned after the menu closes (menu_up) */
    for (i = 0; i < MAX_PENDING && n < SPAWNS_PER_TICK; i++) {
        Pending *q = &s_pend[i];
        uint64_t id;
        uint8_t *a;
        Copy *c;
        if (!q->used) continue;
        if (q->m.room != s_room || q->m.place != s_place) { if (tick() - q->at > PENDING_TTL) q->used = 0; continue; }
        id = msg_id(&q->m);
        q->used = 0;
        if (copy_live(id, q->echo)) continue;
        if (!mp_is_host() && q->echo) continue;
        if (mp_is_host() && !entry_find(id)) continue;   /* removed meanwhile */
        n++;
        if (!(c = copy_new())) continue;
        if (!(a = spawn_copy(&q->m, q->echo ? ECHO_DX : 0))) { c->used = 0; mp_log("ground items: could not spawn item %u", *(uint16_t *)q->m.item & 0x7FF); continue; }
        c->id = id; c->actor = a; c->echo = q->echo; c->room = q->m.room; c->place = q->m.place;
        /* a guest's own item it no longer had (its world reloaded, or the game removed it behind a
         * fade): it is this player's item again, so it expires here and is re-announced like one */
        c->origin = (uint8_t)(!mp_is_host() && !q->echo && (int)(id >> 32) == s_me);
        mp_log("ground items: spawned %u/%u (item %u x%u)%s", (unsigned)(id >> 32), (unsigned)id, *(uint16_t *)q->m.item & 0x7FF,
               *(uint16_t *)q->m.item >> 11, q->echo ? " as the echo" : c->origin ? " (mine again)" : "");
        flight_copy_spawned((int)(id >> 32), *(uint16_t *)q->m.item, q->m.x + (q->echo ? ECHO_DX : 0), q->m.y);   /* the landed flight visual goes */
    }
}

/* ---------------------------------------------------------------- place */

/* Leaving a place: the claim ends; items (copies and this player's own) stay tracked, since the game
 * keeps their actors (in their room) until it destroys them; the destroy wrapper forgets them then.
 * Watches of items in a maze room go, except the carried item (scan_hand watches it again): an item
 * resting on the old cell must not be shared under the new one. A watched item in any other room
 * stays watched (mapjthrow): share() takes its room from the actor, so an item thrown just before the
 * player went through an exit is shared where it comes to rest, on the place it was thrown on. */
static void place_changed(void)
{
    int i;
    uint8_t *p = player(), *h = p ? AT(uint8_t *, p, A_CARRIER) : NULL;
    if (s_claim.active) {
        if (s_claim.granted) { if (s_claim.spot) spot_release(); else report_release(s_claim.id); }
        s_claim.active = 0;
    }
    /* an item made this tick or the last stays watched: it belongs to the new place (a maze cell's
     * floor items spawn as the cell is entered) */
    for (i = 0; i < MAX_WATCH; i++)
        if (s_watch[i].used && s_watch[i].actor != h && tick() - s_watch[i].since > 1
            && (!s_watch[i].actor || fl_maze_room(AT(uint16_t, s_watch[i].actor, A_ROOM_ID)))) s_watch[i].used = 0;
}

static void arrived(void)
{
    if (mp_is_host()) host_enter(0, s_room, s_place, 0);
    else s_enterValid = 0;
}

/* Guest: this player's own items to the host again, then GI_ENTER. Reliable and ordered, so the host
 * has taken (or refused) the re-announced items before it lists; a re-announce of an item the host
 * removed is answered with a GI_DESPAWN. all: every place (after a full snapshot), else this one. */
static void send_enter(int all)
{
    MsgGround m;
    int i;
    if (s_unsharedN) {   /* first, the own items that became plain while sharing was off: the host drops them */
        for (i = 0; i < s_unsharedN; i++) send_host(GI_GONE, s_unshared[i], 0);
        mp_log("ground items: %d item(s) of mine stayed local while sharing was off; removed from the others", s_unsharedN);
        s_unsharedN = 0;
    }
    for (i = 0; i < MAX_COPIES; i++) {
        Copy *c = &s_copy[i];
        if (!c->used || !c->origin || c->gone || !c->actor || !resting(c->actor) || dying(c->actor)) continue;
        if (!all && (c->room != s_room || c->place != s_place)) continue;
        msg_init(&m, GI_SPAWN, c->id);
        m.room = c->room; m.place = c->place;
        m.x = AT(int32_t, c->actor, A_X); m.y = AT(int32_t, c->actor, A_Y);
        memcpy(m.item, c->actor + A_RECORD, sizeof m.item);
        mp_ground_send(0, &m, sizeof m);
    }
    msg_init(&m, GI_ENTER, 0);
    m.room = s_room; m.place = s_place;
    m.arg = (uint8_t)(all ? GIE_ALL : 0);
    if (!++s_enterSeq) ++s_enterSeq;
    m.serial = s_enterSeq;
    mp_ground_send(0, &m, sizeof m);
    s_enterValid = 1; s_enterRoom = s_room; s_enterPlace = s_place; s_enterAt = tick(); s_enterAll = all;
    if (all) { s_allWanted = 0; s_allPending = 1; }
}

/* Guest: the host's closing GI_ENTER for the last request. Everything tracked on the listed place (or
 * on any place, GIE_ALL) that the host did not list since the request went out is gone in the host's
 * world: removed here, this player's own items included. */
static void enter_answered(int all)
{
    int i, n = 0;
    for (i = 0; i < MAX_COPIES; i++) {
        Copy *c = &s_copy[i];
        if (!c->used || c->gone || c->seenAt > s_enterAt) continue;
        if (!all && (c->room != s_enterRoom || c->place != s_enterPlace)) continue;
        local_despawn(c->id, 0);
        n++;
    }
    for (i = 0; i < MAX_PENDING; i++)
        if (s_pend[i].used && s_pend[i].at <= s_enterAt && (all || (s_pend[i].m.room == s_enterRoom && s_pend[i].m.place == s_enterPlace)))
            s_pend[i].used = 0;
    if (n) mp_log("ground items: %d item(s) the host no longer has were removed here (%s)", n, all ? "every place" : "this place");
}

static void track_place(void)
{
    uint16_t room;
    uint32_t place;
    if (!field_ok()) { s_settle = 0; s_wasOut = 1; return; }
    room = RF4V(uint16_t, RVA_g_currentRoomId);
    place = monsters_place_key();
    if (!s_haveRoom || room != s_room || place != s_place) {
        place_changed();
        s_room = room; s_place = place; s_haveRoom = 1;
        s_settled = 0; s_settle = 0;
    } else if (s_wasOut && s_settled) {   /* back from a fade on the same place: arrive again (the host re-sends, copies are deduplicated) */
        s_settled = 0; s_settle = 0;
    }
    s_wasOut = 0;
    if (!s_settled && ++s_settle >= SETTLE_TICKS) { s_settled = 1; arrived(); }
}

static void end_sharing(int destroyCopies)
{
    clear_local(destroyCopies);
    flight_clear(destroyCopies);
    furn_clear(destroyCopies);   /* parked furniture back in play (or forgotten with the world) */
    s_spotMng = NULL;   /* the manager is found again at its next spawn */
    memset(s_spotClaim, 0, sizeof s_spotClaim);
    memset(s_ent, 0, sizeof s_ent);
    memset(s_pOn, 0, sizeof s_pOn);
    memset(&s_claim, 0, sizeof s_claim);
    s_enterValid = s_enterAll = s_allPending = 0;
    s_haveRoom = s_settled = s_settle = 0;
}

/* ---------------------------------------------------------------- public */

int grounditems_install(void)
{
    int i, n = 0;
    for (i = 0; i < (int)(sizeof s_sig / sizeof s_sig[0]); i++)
        if (memcmp(RF4(s_sig[i].rva), s_sig[i].b, s_sig[i].n)) {
            mp_log("ground items: %s (+%X) has unexpected bytes; shared ground items off", s_sig[i].name, s_sig[i].rva);
            return 0;
        }
    if (!hook_call(GI_RVA_PickupSite, GI_RVA_Player_PickUpOrCarry, (void *)pickup_hook)) {
        mp_log("ground items: pickup hook failed; shared ground items off");
        return 0;
    }
    for (i = 0; i < (int)(sizeof s_dropSite / sizeof s_dropSite[0]); i++) {
        if (hook_call(s_dropSite[i].site, GI_RVA_ItemDrop_SpawnInWorld, (void *)drop_hook)) n++;
        else mp_log("ground items: drop site +%X (%s) not hooked; those items stay local", s_dropSite[i].site, s_dropSite[i].what);
    }
    if (!hook_call(GI_RVA_SearchSpawnSite, GI_RVA_SearchItem_RollSpots, (void *)spot_roll_hook))
        mp_log("ground items: search spot hook failed; a search spot item can be picked up on every PC");
    {   /* one-time pickups (MOBJ 35): the same roll on every PC, the pickup the search-spot way */
        uint64_t e = (uint64_t)RF4(GI_RVA_Init_OneTimeItem), w = (uint64_t)once_init;
        s_onceOk = hook_call(GI_RVA_OneTimeSpawnSite, GI_RVA_Item_SpawnVisualTask, (void *)once_spawn_hook)
                && patch_bytes(GI_RVA_g_mapObjTypeInitTable + 8u * 35, (const uint8_t *)&e, (const uint8_t *)&w, 8, "map object init 35 (one-time pickup)");
        if (!s_onceOk) mp_log("ground items: one-time pickups not shared (a mushroom spot rolls on each PC)");
    }
    if (!hook_call(GI_RVA_KillDropSite, GI_RVA_ItemDrop_SpawnInWorld, (void *)kill_drop_hook))
        mp_log("ground items: kill drop site +%X not hooked; monster drops stay local", GI_RVA_KillDropSite);
    if (install_cleanup_hook()) {
        if (!hook_call(GI_RVA_BossCrystalDropSite, GI_RVA_ItemDrop_SpawnInWorld, (void *)boss_drop_hook))
            mp_log("ground items: boss crystal drop site +%X not hooked; crystals stay local", GI_RVA_BossCrystalDropSite);
        if (!hook_call(GI_RVA_BossOrbDropSite, GI_RVA_ItemDrop_SpawnInWorld, (void *)boss_drop_hook))
            mp_log("ground items: boss orb drop site +%X not hooked; orbs stay local", GI_RVA_BossOrbDropSite);
    } else mp_log("ground items: Actor_OnDefeatedCleanup hook failed; boss drops stay local");
    if (!hook_call(GI_RVA_FloorItemSite, GI_RVA_Item_SpawnVisualTask, (void *)floor_item_hook))
        mp_log("ground items: maze floor item site +%X not hooked; those items stay on the cell authority's PC", GI_RVA_FloorItemSite);
    s_fOk = !memcmp(RF4(GI_RVA_str_furniture), "furniture", 10);
    memset(s_fHolder, FURN_FREE, sizeof s_fHolder);
    s_fMine.slot = -1;
    if (!s_fOk) mp_log("ground items: furniture task name not found; carried furniture stays local");
    else {
        static const uint8_t kBreak[10] = { 0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18 };
        uint64_t want = (uint64_t)RF4(GI_RVA_Op_BreakFurniture), mine = (uint64_t)(void *)furn_break_hook;
        if (!hook_call(GI_RVA_PickUpHostObjectSite, GI_RVA_Player_PickUpOrCarry, (void *)furn_pick_hook))
            mp_log("ground items: furniture lift (+%X) not hooked; lifts are told to the host after the fact", GI_RVA_PickUpHostObjectSite);
        if (memcmp(RF4(GI_RVA_Op_BreakFurniture), kBreak, sizeof kBreak)
            || !patch_bytes(GI_RVA_SceneActionTable + 8u * GI_OP_BREAK_FURNITURE, (const uint8_t *)&want, (const uint8_t *)&mine, 8, "op 590 (break furniture guard)"))
            mp_log("ground items: op 590 not wrapped; a piece another player carries can still be broken from a menu opened before");
    }
    s_serial = GetTickCount() << 8;
    s_ok = 1;
    mp_log("ground items: installed (%d/%d drop sites)", n, (int)(sizeof s_dropSite / sizeof s_dropSite[0]));
    return 1;
}

void grounditems_tick(int local_echo)
{
    int active;
    if (!s_ok) return;
    puppet_lift_tick();   /* after monsters_tick / companions_tick: actors other players carry, drawn above them */
    s_lastTick = tick();
    s_echo = local_echo;
    active = mp_world_ready() && (local_echo || mp_session_running());
    if (!active) {
        if (s_active) { s_active = 0; s_paused = 1; s_pauseTicks = 0; flight_clear(mp_world_ready()); }
        /* nobody shares this world for a moment (a guest's resync or lone night: its M_LOADED unsyncs it):
         * wait before the table and the copies go. The host ended at once before, so after the only
         * guest's resync its GIE_ALL found an empty table and dropped the copies of every host item,
         * which stayed unshared on the host */
        if (s_paused && (local_echo || !mp_world_ready() || ++s_pauseTicks > PAUSE_MAX)) {
            if (!mp_is_host() && mp_world_ready()) note_unshared();
            end_sharing(mp_world_ready());
            s_paused = 0;
            mp_log("ground items: sharing stopped");
        }
        return;
    }
    if (s_paused) { s_paused = 0; s_enterValid = 0; mp_log("ground items: sharing resumed"); }   /* re-enter: the host lists the place again */
    s_active = 1;
    s_me = mp_player_index();
    track_place();
    flight_tick();   /* items in flight: this player's to the others, the others' drawn here */
    furn_tick();     /* carried furniture: who holds what, parked in the holders' hands here */
    if (!s_settled) return;
    /* a newer request replaces an unanswered one; one asking for every place keeps that scope */
    if (!mp_is_host() && (s_allWanted || !s_enterValid || s_enterRoom != s_room || s_enterPlace != s_place))
        send_enter(s_allWanted || s_allPending);
    spot_sweep();
    scan_copies();
    scan_hand();
    scan_watches();
    run_pending();
    claim_tick();
    if (mp_is_host()) host_tick();
}

int grounditems_on_message(int peer, const uint8_t *msg, int len)
{
    const MsgGround *m = (const MsgGround *)msg;
    uint64_t id;
    if (len >= 1 && msg[0] == M_FLIGHT) { flight_on_message(peer, msg, len); return 1; }
    if (len < 1 || msg[0] != M_GROUND) return 0;
    if (len < (int)sizeof(MsgGround) || m->ver != GI_VER || !s_ok) return 1;
    if (m->kind >= GI_FURN_CLAIM && m->kind <= GI_FURN_DOWN) { if (s_fOk) furn_on_message(peer, m); return 1; }
    id = msg_id(m);
    if (mp_is_host()) {
        MsgGround r;
        if (peer < 1 || peer > 3 || !mp_peer_synced(peer)) return 1;
        switch (m->kind) {
        case GI_ENTER:   /* every live item there (GIE_ALL: everywhere), then this marker: the list is complete */
            host_enter(peer, m->room, m->place, m->arg == GIE_ALL);
            msg_init(&r, GI_ENTER, 0);
            r.from = 0; r.room = m->room; r.place = m->place; r.arg = m->arg; r.serial = m->serial;
            mp_ground_send(peer, &r, sizeof r);
            break;
        case GI_SPAWN:
            if (m->owner != peer) break;
            if (!ng_item_slot_ok(m->item)) {   /* secgame: never shared on to the others (DESIGN.md section 21.2) */
                NG_LOG_LIMITED("ground items: player %d shared item id %u (not an item); refused", peer + 1, *(const uint16_t *)m->item & 0x7FF);
                break;
            }
            switch (host_spawn(peer, m)) {
            case 0:    /* not shared: the owner keeps it as a plain item */
                msg_init(&r, GI_DESPAWN, id);
                r.from = 0; r.arg = GID_UNSHARED;
                mp_ground_send(peer, &r, sizeof r);
                mp_log("ground items: the table is full; player %d's item stays local", peer + 1);
                break;
            case -1:   /* taken or gone while that player was away from the session: its copy goes */
                msg_init(&r, GI_DESPAWN, id);
                r.from = 0; r.arg = GID_TAKEN;
                mp_ground_send(peer, &r, sizeof r);
                mp_log("ground items: player %d re-announced %u/%u, which is gone; removed there", peer + 1, (unsigned)(id >> 32), (unsigned)id);
                break;
            }
            break;
        case GI_CLAIM:
            msg_init(&r, GI_GRANT, id);
            r.from = 0;
            r.arg = (uint8_t)host_claim(peer, id);
            mp_ground_send(peer, &r, sizeof r);
            break;
        case GI_TAKEN:   host_taken(peer, id); break;
        case GI_RELEASE: host_release(peer, id); break;
        case GI_GONE:    host_gone(peer, id); break;
        case GI_SPOT: {  /* a search-spot pickup: for me and every other guest */
            int p;
            spot_note(m->place, m->room, m->x, m->y);
            host_spot_clear(-1, m->place, m->room, m->x, m->y);
            spot_sweep();
            r = *m;
            r.from = (uint8_t)peer;
            for (p = 1; p < 4; p++) if (p != peer && mp_peer_synced(p)) mp_ground_send(p, &r, sizeof r);
            break;
        }
        case GI_SPOT_CLAIM:   /* a search-spot pickup: the first claim wins */
            r = *m;
            r.kind = GI_SPOT_GRANT;
            r.from = 0;
            r.arg = (uint8_t)host_spot_claim(peer, m->place, m->room, m->x, m->y);
            mp_ground_send(peer, &r, sizeof r);
            if (r.arg != GIG_GRANTED)
                mp_log("ground items: player %d's search spot pickup on map %u (%d, %d) refused (%s)", peer + 1, m->room,
                       m->x >> 12, m->y >> 12, r.arg == GIG_GONE ? "taken" : "someone else is picking it up");
            break;
        case GI_SPOT_RELEASE:
            host_spot_clear(peer, m->place, m->room, m->x, m->y);
            break;
        }
        return 1;
    }
    if (peer != 0) return 1;
    if (m->kind == GI_SPOT) { spot_note(m->place, m->room, m->x, m->y); spot_sweep(); return 1; }   /* also while paused */
    if (m->kind == GI_SPOT_GRANT) {   /* the answer to my search-spot claim */
        if (!s_claim.active || !s_claim.spot || s_claim.granted || s_claim.seed != m->place || s_claim.map != m->room
            || s_claim.x != m->x || s_claim.y != m->y) return 1;
        if (m->arg == GIG_GRANTED) { s_claim.granted = 1; s_claim.grantedAt = tick(); }
        else { s_claim.active = 0; spot_refused(m->place, m->room, m->x, m->y, m->arg); }
        return 1;
    }
    if (!s_active) return 1;
    switch (m->kind) {
    case GI_SPAWN: {   /* a copy I have is still live; a new one is spawned when it lies on my place */
        Copy *c = copy_live(id, 0);
        if (c) c->seenAt = tick();
        else if (s_haveRoom && m->room == s_room && m->place == s_place) queue_spawn(m, 0);
        break;
    }
    case GI_ENTER:   /* the host's list for my last request is complete */
        if (s_enterValid && m->serial == s_enterSeq) {
            enter_answered(s_enterAll);
            if (s_enterAll) s_allPending = 0;
        }
        break;
    case GI_GRANT:
        if (!s_claim.active || s_claim.id != id || s_claim.granted) break;
        if (m->arg == GIG_GRANTED) { s_claim.granted = 1; s_claim.grantedAt = tick(); }
        else { s_claim.active = 0; refused(id, m->arg); }
        break;
    case GI_DESPAWN:
        if (m->arg == GID_UNSHARED) {   /* the host could not share my item: it stays a plain local item */
            int i;
            for (i = 0; i < MAX_COPIES; i++) if (s_copy[i].used && s_copy[i].id == id) s_copy[i].used = 0;
            break;
        }
        local_despawn(id, 1);
        break;
    }
    return 1;
}

void grounditems_player_left(int peer, int disconnected)
{
    int i;
    if (!s_ok || !mp_is_host() || peer < 1 || peer > 3) return;
    if (disconnected)   /* its own items (on every place: they outlive map changes) stay on its PC as plain items: remove the shared copies */
        for (i = 0; i < MAX_ENTRIES; i++)
            if (s_ent[i].used && (int)(s_ent[i].id >> 32) == peer)
                remove_entry(&s_ent[i], peer, GID_OWNER_LEFT, 1);
    s_pOn[peer] = 0;
    furn_player_left(peer);
    for (i = 0; i < MAX_ENTRIES; i++) if (s_ent[i].used && s_ent[i].claimBy == peer) s_ent[i].claimBy = -1;
    for (i = 0; i < SPOT_CLAIMS; i++) if (s_spotClaim[i].used && s_spotClaim[i].by == peer) s_spotClaim[i].used = 0;
}

void grounditems_session_end(void)
{
    if (!s_ok) return;
    if (s_active) mp_log("ground items: session ended; other players' items removed here");
    end_sharing(1);
    s_unsharedN = 0;
    s_active = s_paused = 0;
}

void grounditems_reset(void)
{
    if (!s_ok) return;
    end_sharing(0);
    s_unsharedN = 0;   /* gone with the world; the host keeps those entries (see grounditems_player_left) */
    s_active = s_paused = 0;
}

/* desync.c (syncguard): what this PC lists on a place, as a count and an id digest (grounditems.h) */
int grounditems_place_digest(uint16_t room, uint32_t place, uint16_t *count, uint32_t *xr)
{
    uint32_t x = 0;
    int i, n = 0;
    if (!s_ok || !s_active || s_paused) return -1;
    if (mp_is_host()) {
        for (i = 0; i < MAX_ENTRIES; i++)
            if (s_ent[i].used && s_ent[i].room == room && s_ent[i].place == place) { n++; x ^= (uint32_t)(s_ent[i].id ^ (s_ent[i].id >> 32)) * 2654435761u; }
    } else {
        if (!s_settled || s_room != room || s_place != place) return -1;
        for (i = 0; i < MAX_COPIES; i++)
            if (s_copy[i].used && !s_copy[i].gone && s_copy[i].room == room && s_copy[i].place == place) { n++; x ^= (uint32_t)(s_copy[i].id ^ (s_copy[i].id >> 32)) * 2654435761u; }
    }
    if (count) *count = (uint16_t)n;
    if (xr) *xr = x;
    return 0;
}

void grounditems_on_full_applied(void)
{
    if (!s_ok || mp_is_host()) return;
    s_allWanted = 1;   /* sent from grounditems_tick once sharing runs and this PC is settled */
}
