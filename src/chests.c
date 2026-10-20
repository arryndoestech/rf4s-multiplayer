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
 * Maze chests (chars 141/142, no flag) are not handled here (monsters.c shares the maze cells). */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "patch.h"
#include "rf4s.h"

int mp_world_ready(void);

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

typedef void (__fastcall *InitFn)(void *actor, void *desc);
typedef void (__fastcall *OpenFn)(void *a1, void *a2, void *target);
typedef void (__fastcall *ActorFn)(void *actor);
typedef void (__fastcall *DestroyFn)(void *actor, void *arg);

#define MAX_OBJ 96
static struct { uint8_t *actor; int16_t flag; DestroyFn orig; } s_obj[MAX_OBJ];
static int s_ok, s_tick;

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

static void remove_obj(uint8_t *a, const char *why)
{
    int f = AT(int16_t, AT(uint8_t *, a, A_STATS), ST_FLAG);
    mp_log("chests: %s (flag %d) %s; removed here", (AT(uint32_t, a, A_STATUS) & SF_CARRY) ? "crate" : "chest", f, why);
    ((ActorFn)RF4(RVA_Task_MarkForDestruction))(a);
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
    if (!skip) ((OpenFn)RF4(RVA_WorldObject_OnBreakDropLoot))(a1, a2, target);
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
    if (!s_ok || ++s_tick % 6 || !mp_world_ready() || !mp_others_present()) return;
    me = RF4V(uint8_t *, RVA_g_playerActor);
    for (i = 0; i < MAX_OBJ; i++) {
        uint8_t *a = s_obj[i].actor;
        if (!a) continue;
        if (dying(a)) continue;                                   /* its destroy wrapper forgets it */
        if (!flag_set(s_obj[i].flag)) continue;
        if (me && AT(uint8_t *, me, A_CARRIED) == a) continue;     /* carried here: this player throws it */
        remove_obj(a, "was opened by another player");
    }
}
