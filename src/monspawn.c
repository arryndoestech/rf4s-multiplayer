/* monspawn.c: monsters that map scenes spawn follow the map authority (DESIGN.md section 10,
 * "Scene-spawned monsters"). See monspawn.h.
 *
 * The rooms that seal themselves until their monsters are dead (the walk-in fights of the late
 * dungeons, the arena rooms) do not get those monsters from the Gen spawner (gate_mng, monsters.c):
 * a map scene spawns them with SpawnEventActor (ops 153..155) and then places a seal door with
 * SpawnMapEntity(47). Every PC runs its own copy of the scene, so every PC had its own monsters, and
 * monsters.c shared none of them (they are in no kill-list slot). Here:
 *   authority: its live hostile scene monsters go into free kill-list slots while another player is on
 *     the place; monsters.c tracks and streams them like gate monsters (monspawn_track), flagged
 *     MSF_EVENT;
 *   mirror: monsters.c binds this PC's own copy of such a monster (same char, nearest) in place as the
 *     mirror once no scene runs here (event_bind), or shows a plain mirror; a plain mirror gives way to
 *     an own copy that appears later (monsters_event_tick). An own copy without a streamed counterpart
 *     stays this PC's (the scene ran only here).
 * Town-event, quest/request and story scenes (primary banks 48..224) run on ONE PC (events.c). Their
 * monsters (and bosses) are shared from that PC: on the authority they are tracked like map-scene
 * monsters (the other PCs have no copy and show plain mirrors); on a mirror PC their appearance asks
 * the authority to hand the place over (monsters_want_place), so the scene's PC simulates them; and
 * while they live (or such a scene runs) the authority does not hand the place away when paused
 * (monspawn_scene_fight). Monsters of other primary-bank scenes (villager banks) stay per PC.
 * The seal doors (MonsterGate_TickSealDoorUntilClear +0x14E900 -> MonsterGate_TickSpawnUntilClearedThenSetFlag
 * +0x14EB20) count the kill list (KillAggregate_CountLiveTargets +0x1E6130, KillAggregate_CountActiveExclude141_142
 * +0x1E60B0) plus mng +1284; mirrors are in the kill list and bound own copies stay in the mng, so each
 * PC's door opens when the authority's monsters are dead, and the door's zone-2 flag (actor +304 -> +320)
 * reaches the others through the game_flags region.
 *
 * Game structures used (RF4S.exe IDB, read-only):
 *   g_eventActorMng (+0xE98E08) -> the "c_event_mng" task work (EventActorMng_Tick +0x1D36A0): 40-byte
 *     records from +0, count u32 at +1280 (32 at most), u32 +1284 = live event monsters (chars 48..253).
 *     Record +0 u16 event key (0 = unregistered), +2 u16 char, +10 u16 flags (1 spawn pending, 2 remove:
 *     UnregisterEventActor +0x213D50 sets it and zeroes the key), +32 Actor_t* (Actor_SpawnAtPos mode 0,
 *     then MonsterScript_SpawnTaskAndLoadScript mode 1 = wild).
 *   gate_mng work = *g_activeKillAggregateList (+0xE9ABE8): +16 10 x kill-list Actor_t*, +97 u8 count;
 *     Encounter_TickMonsterSpawnSlots (+0x1E6240) reaps an entry whose tick is Actor_TickPendingDestroyCountdown
 *     (+0xA1850), whose task is dying, or whose actor +0x10 has 0x200, and decrements the count.
 *   actor +0x10 flags bit 2: ScriptVMOp_TurnEventActorIntoNpc (op 181, +0x215100) made it a talkable,
 *     peaceful prop (Actor_ResetToTameAndLeaveParty's mark); +0x234 bit 0x80: Script_VMOp_SetEventActorInScriptFlag
 *     (op 173, +0x215BF0), under script control. Neither is shared.
 *   scene VM = *(g_currentSceneContext +0xE3CB10 + 8): +0x70 state (2..4 running), +0x20 bank slot
 *     (MycfBankSlot_t +8 kind: 0 global, 1 primary, 2 map; +0xC bank index). Monsters that appear while
 *     a primary-bank scene of 48..224 runs (town events, quests, story: one PC's scene, events.c) are
 *     shared from the authority only (that scene's PC); other primary banks' monsters stay per PC. */
#include <windows.h>
#include <string.h>
#include "rf4s.h"
#include "patch.h"
#include "monsters.h"
#include "monspawn.h"
#include "scenefight.h"

#define AT(T, p, off) (*(T *)((uint8_t *)(p) + (off)))

#define MS_RVA_g_eventActorMng            0xE98E08
#define MS_RVA_g_activeKillAggregateList  0xE9ABE8
#define MS_RVA_g_currentRoomId            0x9EC578
#define MS_RVA_EventActorMng_Tick         0x1D36A0
#define MS_RVA_Actor_TickPendingDestroy   0xA1850
#define MS_RVA_Monster_TickExpandThenFade 0xA97C0
#define MS_RVA_g_currentSceneContext      0xE3CB10

/* event actor manager */
#define EM_REC          40
#define EM_COUNT        1280
#define EM_MAX          32
#define ER_KEY          0
#define ER_CHAR         2
#define ER_FLAGS        10        /* u16: 1 spawn pending, 2 remove, 4 move task (op 160/161), 8 turn pending (op 163) */
#define ER_ACTOR        32
/* gate_mng */
#define GM_KILL         0x10
#define GM_COUNT        0x61
/* actor */
#define A_TASK          0x000
#define A_CHAR          0x008
#define A_FLAGS         0x010     /* 1 player, 2 turned into a prop (op 181), 0x200 companion, 0x800 boss, 0x10000 defeat event */
#define A_STATS         0x130
#define A_SCRIPTCTL     0x234     /* bit 0x80: under script control (op 173) */
#define S_HP            0
/* task */
#define T_FLAGS         0x20
#define T_TICK          0x38

enum { R_OFF = 0, R_AUTH = 1, R_MIRROR = 2 };

/* EventActorMng_Tick's first 28 bytes: the record loop over count +0x500 (cmp [rcx+500h], r13d), so the
 * record layout above is this build's */
static const uint8_t k_emTick[28] = { 0x48,0x8B,0xC4,0x57,0x41,0x54,0x41,0x55,0x48,0x83,0xEC,0x70,0x45,0x33,
                                      0xED,0x48,0x8B,0xF9,0x45,0x8B,0xE5,0x44,0x39,0xA9,0x00,0x05,0x00,0x00 };

static int       s_ok = -1;       /* -1 not checked yet, 0 off (unexpected bytes), 1 on */
static uint16_t  s_room;
static struct { uint8_t *actor; int slot; } s_ins[10];   /* authority: what we put into the kill list */
static int       s_nIns;
static int       s_fullLogged;
/* per event record: the actor last seen there, the frame it appeared, and the class of the scene that
 * ran when it appeared (SC_*) */
static struct { uint8_t *actor; uint32_t since; uint8_t cls; } s_seen[EM_MAX];
#define SC_MAP  SF_SC_MAP         /* map / global bank, or no scene: every PC runs its own copy */
#define SC_ONE  SF_SC_ONE         /* primary bank 48..224 (town event, quest, story): this PC's alone */
#define SC_TALK SF_SC_TALK        /* another primary bank (villager talk banks): never shared */
static uint32_t  s_lastCls[3] = { 0, 0x80000000u, 0x80000000u };   /* frame a scene of that class last ran here */
#define SEEN_SETTLE 10            /* frames a scene monster exists before it is shared (props get op 181 at once) */

static uint8_t *event_mng(void) { return RF4V(uint8_t *, MS_RVA_g_eventActorMng); }
static uint8_t *gate_mng(void)  { return RF4V(uint8_t *, MS_RVA_g_activeKillAggregateList); }

static int actor_gone(const uint8_t *a)   /* as monsters.c: marked for destruction or fading out */
{
    uint8_t *task = AT(uint8_t *, a, A_TASK);
    void *t;
    if (!task || (AT(uint32_t, task, T_FLAGS) & 0x100)) return 1;
    t = AT(void *, task, T_TICK);
    return t == RF4(MS_RVA_Actor_TickPendingDestroy) || t == RF4(MS_RVA_Monster_TickExpandThenFade);
}

/* a hostile monster char that monsters.c can mirror (share_filter's ranges), not a boss (200..253 go
 * through monsters.c's boss binding) and not a chest (141..143) */
static int hostile(const uint8_t *a)
{
    uint32_t c = AT(uint32_t, a, A_CHAR), f = AT(uint32_t, a, A_FLAGS);
    uint8_t *st = AT(uint8_t *, a, A_STATS);
    if (!st || actor_gone(a) || AT(int32_t, st, S_HP) <= 0) return 0;
    if (!((c >= 48 && c <= 199) || (c >= 359 && c < 392)) || (c >= 141 && c <= 143)) return 0;
    if (f & (1 | 2 | 0x200 | 0x800 | 0x10000)) return 0;
    return !(AT(uint32_t, a, A_SCRIPTCTL) & 0x80);
}

static int rec_count(uint8_t *mng)
{
    uint32_t n = AT(uint32_t, mng, EM_COUNT);
    return (int)(n > EM_MAX ? EM_MAX : n);
}

/* the live actor of record i (registered: key set, no remove pending), else NULL */
static uint8_t *rec_raw(uint8_t *mng, int i)
{
    uint8_t *r = mng + EM_REC * i;
    if (!AT(uint16_t, r, ER_KEY) || (AT(uint16_t, r, ER_FLAGS) & 2)) return NULL;
    return AT(uint8_t *, r, ER_ACTOR);
}
/* ... and only once settled and of a class that may be shared from this side: map-scene monsters
 * both ways (auth 0: a mirror binds its own copy), one-PC scenes' monsters only from the authority */
static uint8_t *rec_actor(uint8_t *mng, int i, int auth)
{
    uint8_t *a = rec_raw(mng, i);
    if (!a || s_seen[i].actor != a || mp_tick() - s_seen[i].since < SEEN_SETTLE) return NULL;
    return sf_share_class(s_seen[i].cls, auth) ? a : NULL;
}

/* the class of the scene running here now (SC_*; SC_MAP also when none runs) */
static int scene_class_now(void)
{
    uint8_t *vm = AT(uint8_t *, RF4(MS_RVA_g_currentSceneContext), 8), *slot;
    uint32_t st;
    if (!vm) return SC_MAP;
    st = AT(uint32_t, vm, 0x70);
    if (st < 2 || st > 4) return SC_MAP;
    slot = AT(uint8_t *, vm, 0x20);
    return slot ? sf_scene_class(st, AT(int32_t, slot, 8), AT(int32_t, slot, 0xC)) : SC_MAP;
}

/* a monster or boss a scene could make the player fight: monsters.c's char ranges (bosses included),
 * not a chest, not a talkable prop / companion / player, alive (script control allowed: an intro) */
static int fightable(const uint8_t *a)
{
    uint32_t c = AT(uint32_t, a, A_CHAR), f = AT(uint32_t, a, A_FLAGS);
    uint8_t *st = AT(uint8_t *, a, A_STATS);
    if (!st || actor_gone(a) || AT(int32_t, st, S_HP) <= 0) return 0;
    if (!((c >= 48 && c <= 253) || (c >= 359 && c < 392)) || (c >= 141 && c <= 143)) return 0;
    return !(f & (1 | 2 | 0x200));
}

/* every frame: classify the actors that appeared in the records since the last frame */
static void classify(uint8_t *mng)
{
    uint32_t now = mp_tick();
    int i, n = rec_count(mng), c = scene_class_now(), cls;
    if (c != SC_MAP) s_lastCls[c] = now;
    /* the op runs inside the task chain, after this tick; a villager-bank scene wins (never shared) */
    cls = sf_appear_class(now, s_lastCls[SC_ONE], s_lastCls[SC_TALK]);
    for (i = 0; i < EM_MAX; i++) {
        uint8_t *a = i < n ? rec_raw(mng, i) : NULL;
        if (a == s_seen[i].actor) continue;
        s_seen[i].actor = a;
        s_seen[i].since = now;
        s_seen[i].cls = (uint8_t)(a ? cls : SC_MAP);
        if (a && cls == SC_ONE && fightable(a))
            mp_log("monspawn: scene monster char %u appeared in a town-event/quest/story scene: this PC simulates it for the place", AT(uint32_t, a, A_CHAR));
        else if (a && cls == SC_TALK && hostile(a))
            mp_log("monspawn: scene monster char %u appeared in a villager-bank scene: stays this PC's", AT(uint32_t, a, A_CHAR));
    }
}

int monspawn_scene_fight(int strict)
{
    uint8_t *mng;
    int i, n;
    if (s_ok != 1 || !mp_world_ready() || !(mng = event_mng())) return 0;
    for (i = 0, n = rec_count(mng); i < n; i++) {
        uint8_t *a = rec_raw(mng, i);
        uint32_t c;
        if (!a || s_seen[i].actor != a || s_seen[i].cls != SC_ONE || mp_tick() - s_seen[i].since < SEEN_SETTLE || !fightable(a))
            continue;
        c = AT(uint32_t, a, A_CHAR);
        /* strict (asking for the place): a hostile one as monsters.c shares it, or a boss */
        if (!strict || hostile(a) || (c >= 200 && c <= 253 && (AT(uint32_t, a, A_FLAGS) & 0x800))) return 1;
    }
    return 0;
}

int monspawn_track(const uint8_t *actor)
{
    uint8_t *mng;
    int i, n;
    if (s_ok != 1 || !actor || !(mng = event_mng())) return 0;
    for (i = 0, n = rec_count(mng); i < n; i++)
        if (rec_actor(mng, i, 1) == actor) return hostile(actor);
    return 0;
}

int monspawn_own_event_monsters(uint8_t **out, int max)
{
    uint8_t *mng;
    int i, n, k = 0;
    if (s_ok != 1 || !(mng = event_mng())) return 0;
    for (i = 0, n = rec_count(mng); i < n && k < max; i++) {
        uint8_t *a = rec_actor(mng, i, 0);
        if (a && hostile(a)) out[k++] = a;
    }
    return k;
}

int monspawn_scene_drives(const uint8_t *actor, int *turn)
{
    uint8_t *mng, *vm, *slot;
    uint32_t st;
    int i, n;
    if (turn) *turn = 0;
    if (s_ok != 1 || !actor || !(mng = event_mng())) return 0;
    vm = AT(uint8_t *, RF4(MS_RVA_g_currentSceneContext), 8);
    if (!vm || (st = AT(uint32_t, vm, 0x70)) < 2 || st > 4) return 0;
    slot = AT(uint8_t *, vm, 0x20);
    if (slot && AT(int32_t, slot, 8) == 1) return 0;   /* a primary bank (talk, town event, story): not its scene */
    for (i = 0, n = rec_count(mng); i < n; i++)
        if (rec_raw(mng, i) == actor) {
            if (turn) *turn = (AT(uint16_t, mng + EM_REC * i, ER_FLAGS) & 8) != 0;
            return 1;
        }
    return 0;
}

static int kill_slot_of(uint8_t *gm, const uint8_t *a)
{
    int s;
    for (s = 0; s < 10; s++) if (AT(uint8_t *, gm, GM_KILL + 8 * s) == a) return s;
    return -1;
}

/* authority: entries still in their slot stay; one that became a prop (op 181) or went under script
 * control while alive leaves the kill list again (monsters.c reports it as DESPAWN, the mirrors go);
 * a dead one is left to the game's reaper (monsters.c reads its HP for the KILL) */
static void auth_keep(uint8_t *gm)
{
    int i, k = 0;
    for (i = 0; i < s_nIns; i++) {
        uint8_t *a = s_ins[i].actor;
        int s = s_ins[i].slot;
        if (AT(uint8_t *, gm, GM_KILL + 8 * s) != a) continue;              /* reaped (or replaced) */
        if (!actor_gone(a) && AT(uint8_t *, a, A_STATS) && AT(int32_t, AT(uint8_t *, a, A_STATS), S_HP) > 0 && !monspawn_track(a)) {
            AT(uint8_t *, gm, GM_KILL + 8 * s) = NULL;
            if (AT(uint8_t, gm, GM_COUNT)) AT(uint8_t, gm, GM_COUNT)--;
            mp_log("monspawn: scene monster char %u is no longer hostile (prop or scripted); not shared any more",
                   AT(uint32_t, a, A_CHAR));
            continue;
        }
        s_ins[k++] = s_ins[i];
    }
    s_nIns = k;
}

/* authority, another player on the place: every live hostile scene monster not in the kill list goes
 * into a free slot (as mir_enter_kill_list: slot + count) */
static void auth_insert(uint8_t *gm, uint8_t *mng)
{
    int i, n, s;
    for (i = 0, n = rec_count(mng); i < n && s_nIns < 10; i++) {
        uint8_t *a = rec_actor(mng, i, 1);
        if (!a || !hostile(a) || kill_slot_of(gm, a) >= 0) continue;
        if ((s = kill_slot_of(gm, NULL)) < 0) {
            if (!s_fullLogged) mp_log("monspawn: kill list full; scene monster char %u stays this PC's", AT(uint32_t, a, A_CHAR));
            s_fullLogged = 1;
            return;
        }
        AT(uint8_t *, gm, GM_KILL + 8 * s) = a;
        AT(uint8_t, gm, GM_COUNT)++;
        s_ins[s_nIns].actor = a;
        s_ins[s_nIns].slot = s;
        s_nIns++;
        mp_log("monspawn: scene monster char %u (event key %u) shared from kill-list slot %d", AT(uint32_t, a, A_CHAR),
               AT(uint16_t, mng + EM_REC * i, ER_KEY), s);
    }
}

void monspawn_tick(void)
{
    uint8_t *gm, *mng;
    int role;
    if (s_ok < 0) {
        s_ok = memcmp(RF4(MS_RVA_EventActorMng_Tick), k_emTick, sizeof k_emTick) == 0;
        mp_log(s_ok ? "monspawn: scene-spawned monsters are shared" : "monspawn: EventActorMng_Tick differs; scene-spawned monsters stay per PC");
    }
    if (!s_ok) return;
    role = monsters_place_role(NULL);
    gm = gate_mng();
    mng = event_mng();
    /* a room change or a world teardown destroyed every actor: forget, touch nothing */
    if (!mp_world_ready() || !gm || !mng || RF4V(uint16_t, MS_RVA_g_currentRoomId) != s_room || role != R_AUTH) {
        s_nIns = 0;
        s_fullLogged = 0;
        s_room = RF4V(uint16_t, MS_RVA_g_currentRoomId);
    }
    if (!mp_world_ready() || !gm || !mng) { memset(s_seen, 0, sizeof s_seen); return; }
    classify(mng);
    if (role == R_AUTH) {
        auth_keep(gm);
        if (mp_map_others() > 0) auth_insert(gm, mng);
    } else if (role == R_MIRROR) {
        monsters_event_tick();
        /* this PC's town-event / quest / story scene spawned a fight here: its PC must simulate it */
        if (mp_map_others() > 0 && monspawn_scene_fight(1)) monsters_want_place();
    }
}
