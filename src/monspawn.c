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
 *     shared from the authority only (that scene's PC); other primary banks' monsters stay per PC.
 *
 * v11, event actors for everyone (DESIGN.md section 10, "Event actors for everyone"; rules and wire layout
 * in sceneactors.h). Every PC streams the event actors its scenes spawned (props, NPC-like characters,
 * talkable props after op 181, scripted monsters and figures; not the fights above, which monsters.c
 * shares) as MK_EACTORS while another player is on its place; every other PC there shows each of them as
 * a visual-only copy, driven by that stream (position, height, facing, clip and clip time, loop, hidden,
 * alpha, scale), unless its own event actor list holds a live record of the same key and char (its own
 * scene's actor: never a second copy). A copy is spawned the way EventActorMng_Tick spawns an event actor
 * (Actor_SpawnAtPos +0x15A4E0 under the g_npcStreamingController +0xE12D70 work +0x30 bit 1 guard), then
 * made inert: no state tick, no AI script, a post-tick that only syncs the scene node
 * (Actor_SyncSceneNodeTransformAndAnim +0xA0F60), so it registers no hit, body or talk volume, and it is
 * in no game list (not g_eventActorMng, not the kill list): no scene op, door count, companion or AI
 * target sees it. A copy goes when its sender's whole set no longer lists it (the scene removed it: ops
 * 156 / 180, the record's remove), when the stream stops (EA_STALE), on a room change, or when this PC's
 * own scene spawns the same key and char. While a scene of this PC's own runs (mp_local_scene(0)) the
 * copies are hidden and none is spawned (as puppet.c hides the other players). A player who enters the
 * map gets the sender's whole set with its next message (every 15 ticks at the latest). */
#include <windows.h>
#include <string.h>
#include "rf4s.h"
#include "patch.h"
#include "monsters.h"
#include "monspawn.h"
#include "scenefight.h"
#include "sceneactors.h"
#include "puppet.h"
#include "fault.h"
#include "charmodel.h"
#include "netguard.h"   /* secgame: checks on received values (DESIGN.md section 21.2) */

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
static uint32_t  s_sceneAt;       /* barrierkeep: the last frame a scene of this PC's own ran (mp_local_scene(1)) */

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

/* barrierkeep (Water Ruins trap chest, 2026-10-21): a mirror's own scene spawned hostile monsters that no
 * stream took. Opening a chest whose MOBJ f10 is set queues game event 27 with key 1024 + f10
 * (WorldObject_OnBreakDropLoot +0x1662C0 -> GameEventQueue_PushKind27TwoArg) on the opener's PC only; that
 * map-bank type 2 scene (e.g. tail bank 299 key 1025: four Minotaurs 173, keys 100..103, then two seal doors
 * with flag 164) spawns its monsters there alone. On a mirror they stayed this PC's ("own copy without a
 * streamed counterpart"), so the other players saw none of them. While none of this PC's scene monsters is
 * bound to a streamed one (sf_orphan_want), this PC asks for the place (monsters_want_place, MK_WANT): the
 * authority hands it over, this PC adopts the other monsters and streams its own like any authority. A map
 * scene that ran on every PC binds its copies within SF_ORPHAN_QUIET ticks after it ends, so it never asks. */
static int orphan_fight(uint8_t *mng)
{
    uint32_t now = mp_tick(), oldest = 0;
    int i, n, unbound = 0, bound = 0;
    for (i = 0, n = rec_count(mng); i < n; i++) {
        uint8_t *a = rec_actor(mng, i, 0);
        if (!a || !hostile(a)) continue;
        if (monsters_is_mirror_actor(a)) { bound++; continue; }
        unbound++;
        if (now - s_seen[i].since > oldest) oldest = now - s_seen[i].since;
    }
    return sf_orphan_want(unbound, bound, oldest, now - s_sceneAt);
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

/* ================================================================ v11: event actors for everyone */

#define MS_RVA_g_gameMainTask             0xE12878
#define MS_RVA_g_npcStreamingController   0xE12D70  /* Task_t*: work +0x30 bit 1 is set around EventActorMng_Tick's spawn */
#define MS_RVA_g_playerActor              0xE15078  /* inline Actor_t*[3] */
#define MS_RVA_g_globalGameStateFlags     0xE94F6C
#define MS_RVA_g_currentBossState         0xE95CF0  /* -> the maze's "dung" work, NULL elsewhere; +200 = boss BGM id playing */
#define MS_RVA_g_currentPlayerTaskForCamera 0xE12D68 /* Task_t*: work +40 / +48 = the kill aggregate's attacker slots */
#define MS_RVA_BossBgmTest                0x15B63A  /* in Actor_SpawnByCharId: test rdx,rdx; jz; cmp [rdx+0C8h], r12d */
#define MS_RVA_BossKillAggregateCall      0x15C372  /* test [rdi+10h],800h; jz; cmp [rdi+8],0EDh; jz; mov rcx,rdi; call KillAggregate_SetOrClearAttacker */
#define MS_RVA_Actor_SpawnAtPos           0x15A4E0  /* (parent, char, mode, x_q12, y_q12) -> Task_t* */
#define MS_RVA_Task_MarkForDestruction    0xA17A0   /* (actor) */
#define MS_RVA_Actor_DestroyAndFree       0x9EDC0   /* Actor_DestroyAndFreeResources: Actor_AllocTask's default task +0x50 */
#define MS_RVA_Actor_SyncSceneNode        0xA0F60   /* Actor_SyncSceneNodeTransformAndAnim(actor) */
#define MS_RVA_nsFileArchive_Load         0x241A50  /* (index, flags, -, -) -> data */
#define MS_RVA_nsFileArchive_Release      0x241B80  /* (index, 0) */
#define MS_RVA_Actor_ApplyAnimArchive     0x1B6390  /* Actor_ApplyAnimArchiveToWidget(model, archive) */
#define MS_RVA_SceneNode_SetAlpha         0x1B4620  /* (node, float): kind 1 +1332 (and +1328 = -1), kind 2 +828 */
#define MS_RVA_MonsterScript_RunnerTick   0x1C65A0
#define MS_RVA_EaSpawnSite                0x1D3772  /* mov rax, [rip -> g_npcStreamingController] in EventActorMng_Tick */

/* actor (as monsters.c) */
#define A_NODE          0x018     /* scene node: kind 1 = the model (+0x20), kind 2 = the sprite (+0x28) (Resource_AttachToTask) */
#define A_MODEL         0x020
#define A_SPRITE        0x028
#define A_CB_ANIM_END   0x048
#define A_Z             0x050
#define A_ROOM          0x054     /* EventActorMng_Tick writes the player's +0x54 here */
#define A_X             0x058
#define A_Y             0x05C
#define A_DEPTH         0x060
#define A_VEL           0x070
#define A_DRIFT         0x07C
#define A_SCALE         0x088     /* +0x88/+0x8C/+0x90, Q12 (op 176 Script_VMOp_SetEventActorScale +0x215E70) */
#define A_FACING        0x09C
#define A_FACING_TGT    0x09E
#define A_MODEL_YAW     0x0A2
#define A_ANIM_ORD      0x1CC
#define A_SLOT486       0x1E6     /* i16 +486: farm slot / Actor_SpawnByCharId's event slot, -1 = none */
#define A_ANIM_ID       0x1D0
#define A_CONTROL       0x238     /* 4 hidden (op 171 alpha 0), 0x10 scene-controlled, 0x40 skip the camera-range cull,
                                     0x100, 0x60000000 culled / dying */
#define A_MISC          0x23C     /* 4: culled this frame (the post-tick returns) */
/* scene node */
#define N_KIND          0x000     /* u32: 1 model, 2 sprite */
#define N_FLAGS         0x008     /* 1 hidden, 4 the clip loops (op 167 Script_VMOp_PlayEventActorAnim +0x215740) */
#define N_RES           0x158     /* kind 1: the model resource (+344; SceneNode_SetAlpha needs it) */
#define N_RATE          384       /* float (Sprite_Tick3DAnimations_Type1 +0x1BAD90) */
#define N_TIME          392       /* float */
#define N_ALPHA_SET     0x530     /* kind 1, i32: -1 once SceneNode_SetAlpha wrote the alpha */
#define N_ALPHA         0x534     /* kind 1, float */
#define SPR_ALPHA       0x3C4     /* sprite +964 bits 16..20: op 171's 31-step alpha (Script_VMOp_SetEventActorAlpha +0x2159C0) */
/* task */
#define T_POST_TICK     0x40
#define T_DESTROY       0x50
#define T_FIRST_CHILD   0x60
#define T_CHILD_NEXT    0x70
#define T_WORK          0xB0

typedef void   *(__fastcall *EaSpawnFn)(void *parent, uint16_t chr, char mode, int x, int y);
typedef void    (__fastcall *EaActorFn)(void *actor);
typedef void    (__fastcall *EaDestroyFn)(void *actor, void *arg);
typedef void   *(__fastcall *EaLoadFn)(int index, int flags, int64_t a3, int64_t a4);
typedef void    (__fastcall *EaReleaseFn)(int index, int a2);
typedef void    (__fastcall *EaApplyAnimFn)(void *model, void *archive);
typedef void    (__fastcall *EaAlphaFn)(void *node, float alpha);

/* SceneNode_SetAlpha's first 10 bytes (mov edx,[rcx]; sub edx,1; jz; cmp edx,1: the kind test) and
 * EventActorMng_Tick's load of g_npcStreamingController (48 8B 05 rel32 -> +0xE12D70) */
static const uint8_t k_setAlpha[10] = { 0x8B,0x11,0x83,0xEA,0x01,0x74,0x27,0x83,0xFA,0x01 };
static const uint8_t k_eaSite[7]    = { 0x48,0x8B,0x05,0xF7,0xF5,0xC3,0x00 };
/* the boss branch of Actor_SpawnByCharId (as companions.c checks it): a mismatch leaves boss chars without a copy */
static const uint8_t k_bossBgm[16]  = { 0x48,0x85,0xD2,0x0F,0x84,0xDA,0x00,0x00,0x00,0x44,0x39,0xA2,0xC8,0x00,0x00,0x00 };
static const uint8_t k_bossAggr[26] = { 0xF7,0x47,0x10,0x00,0x08,0x00,0x00,0x74,0x11,0x81,0x7F,0x08,0xED,0x00,0x00,0x00,0x74,0x08,
                                        0x48,0x8B,0xCF,0xE8,0x44,0x09,0xF4,0xFF };
static int s_okBossSpawn = -1;

#define EA_COPIES       32
#define EA_KEEP         4
#define EA_SETTLE       20        /* ticks on the place before copies are spawned (this PC's map-enter scene first) */
#define EA_DTORS        64
typedef struct {
    uint8_t   used;               /* entry in use (actor NULL: not spawned yet) */
    uint8_t   from;               /* player index of the source (1 in the echo) */
    uint8_t   released;           /* removed: no more stream; the entry stays until the destroy */
    uint8_t   echo;               /* the mode=local echo's copy of this PC's own actor */
    uint8_t   spawnFails;
    uint8_t  *actor;
    uint16_t  key, chr;
    uint32_t  born, lastSeen, releasedAt, appliedStamp, ringPos, spawnedAt;
    uint16_t  keep[EA_KEEP];
    int       nkeep;
    EaRingEnt ring[EA_RING];
} EaCopy;
static EaCopy    s_cp[EA_COPIES];
static struct { uint32_t newest, lastRx; double play; int valid; } s_src[4];
static struct { uint8_t *actor; EaDestroyFn orig; } s_dtor[EA_DTORS];   /* kept until the destroy runs */
static int       s_okEa = -1;
static uint16_t  s_rxRoom;
static uint32_t  s_rxSettle;
/* (key, char) whose copy could not be spawned or that the game removed at once: not again for EA_BLOCK ticks
 * on this room (no spawn / destroy churn every message) */
#define EA_BLOCKS       16
#define EA_BLOCK        600
static struct { uint16_t key, chr; uint32_t until; } s_block[EA_BLOCKS];
static int ea_blocked(uint16_t key, uint16_t chr)
{
    int i;
    for (i = 0; i < EA_BLOCKS; i++)
        if (s_block[i].until && s_block[i].key == key && s_block[i].chr == chr && (int32_t)(s_block[i].until - mp_tick()) > 0) return 1;
    return 0;
}
static void ea_block(uint16_t key, uint16_t chr, const char *why)
{
    int i, k = 0;
    for (i = 1; i < EA_BLOCKS; i++) if ((int32_t)(s_block[i].until - s_block[k].until) < 0) k = i;
    s_block[k].key = key;
    s_block[k].chr = chr;
    s_block[k].until = mp_tick() + EA_BLOCK;
    mp_log("monspawn: event-actor copy key %u char %u %s; not again for %d ticks here", key, chr, why, EA_BLOCK);
}
/* sender */
static EaState   s_eaLast[EM_MAX];
static int       s_eaLastN = -1;  /* records in the last set sent; -1 = nothing announced to the place */
static uint32_t  s_eaSentAt, s_eaEmptyAt;

static uint8_t *player0(void) { return ((uint8_t **)RF4(MS_RVA_g_playerActor))[0]; }

/* ---------------------------------------------------------------- sender */

static void ea_capture(uint8_t *a, uint16_t key, int slot, EaState *o)
{
    uint8_t *node = AT(uint8_t *, a, A_NODE), *spr = AT(uint8_t *, a, A_SPRITE);
    uint32_t ctl = AT(uint32_t, a, A_CONTROL), f = AT(uint32_t, a, A_FLAGS), id = AT(uint32_t, a, A_ANIM_ID);
    memset(o, 0, sizeof *o);
    o->key = key;
    o->char_id = (uint16_t)AT(uint32_t, a, A_CHAR);
    o->slot = (uint8_t)slot;
    if ((ctl & 4) || (f & 0x10000000)) o->flags |= EAF_HIDDEN;
    if (f & 2) o->flags |= EAF_PROP;
    if (AT(uint32_t, a, A_SCRIPTCTL) & 0x80) o->flags |= EAF_SCRIPT;
    o->x = AT(int32_t, a, A_X);
    o->y = AT(int32_t, a, A_Y);
    o->z = AT(int32_t, a, A_Z);
    o->depth = AT(int32_t, a, A_DEPTH);
    o->facing = AT(uint16_t, a, A_FACING);
    o->model_yaw = AT(uint16_t, a, A_MODEL_YAW);
    o->anim = id < 0x10000 ? (uint16_t)id : 0;
    o->anim_ord = (uint16_t)AT(uint32_t, a, A_ANIM_ORD);
    o->scale = AT(int32_t, a, A_SCALE);
    if (node) {
        uint32_t kind = AT(uint32_t, node, N_KIND);
        if (AT(uint32_t, node, N_FLAGS) & 4) o->flags |= EAF_LOOP;
        if (kind == 1) {
            float r = AT(float, node, N_RATE) * 256.0f, al = AT(float, node, N_ALPHA);
            o->anim_time = AT(float, node, N_TIME);
            o->rate_q8 = (int16_t)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
            if (AT(void *, node, N_RES) && AT(int32_t, node, N_ALPHA_SET) == -1) {   /* op 171 set an alpha */
                o->flags |= EAF_ALPHA;
                o->alpha = (uint8_t)(al <= 0 ? 0 : al >= 1 ? 255 : (int)(al * 255.0f + 0.5f));
            }
        } else if (kind == 2) o->flags |= EAF_SPRITE;
    }
    if (spr) { o->flags |= EAF_SALPHA; o->salpha = (uint8_t)((AT(uint32_t, spr, SPR_ALPHA) >> 16) & 0x1F); }
}

static void ea_send_chunks(const EaState *st, int n, uint32_t now)
{
    uint8_t buf[sizeof(EaHdr) + EA_PER_MSG * sizeof(EaState)];
    EaHdr *h = (EaHdr *)buf;
    int i = 0;
    do {
        int k = n - i > EA_PER_MSG ? EA_PER_MSG : n - i;
        memset(h, 0, sizeof *h);
        h->tick = now;
        h->flags = n <= EA_PER_MSG ? EAH_FULL : 0;   /* a split set: the receivers rely on EA_STALE */
        memcpy(buf + sizeof *h, st + i, k * sizeof(EaState));
        monsters_send_actors(buf, (int)(sizeof *h + k * sizeof(EaState)), (uint8_t)k);
        i += k;
    } while (i < n);
}

/* every tick: this PC's streamable event actors (ea_stream_ok) to the others on the place: at once (every
 * EA_SEND_EVERY ticks) while something changes, every EA_KEEPALIVE ticks otherwise; an emptied set is
 * announced for 2 seconds (whole-set messages without records), then nothing is sent */
static void ea_send_tick(uint8_t *mng)
{
    EaState cur[EM_MAX];
    uint32_t now = mp_tick();
    int i, n = 0, changed;
    if (!monsters_echo(NULL) && mp_map_others() <= 0) { s_eaLastN = -1; return; }
    for (i = 0; i < rec_count(mng); i++) {
        uint8_t *a = rec_raw(mng, i), *st;
        if (!a) continue;
        st = AT(uint8_t *, a, A_STATS);
        if (!ea_stream_ok(AT(uint32_t, a, A_CHAR), AT(uint32_t, a, A_FLAGS), AT(uint32_t, a, A_SCRIPTCTL), st != NULL,
                          st ? AT(int32_t, st, S_HP) : 0, monsters_actor_shared(a), actor_gone(a), AT(void *, a, A_NODE) != NULL))
            continue;
        ea_capture(a, AT(uint16_t, mng + EM_REC * i, ER_KEY), i, &cur[n++]);
    }
    changed = n != s_eaLastN;
    for (i = 0; i < n && !changed; i++) changed = ea_changed(&cur[i], &s_eaLast[i]);
    if (n == 0) {
        if (s_eaLastN < 0) return;                           /* nothing was announced */
        if (s_eaLastN > 0) s_eaEmptyAt = now;
        else if (now - s_eaEmptyAt > 120) { s_eaLastN = -1; return; }
        if (!changed && now - s_eaSentAt < 30) return;
        ea_send_chunks(cur, 0, now);
        s_eaLastN = 0;
        s_eaSentAt = now;
        return;
    }
    if (!ea_send_due(changed, now - s_eaSentAt)) return;
    ea_send_chunks(cur, n, now);
    memcpy(s_eaLast, cur, n * sizeof cur[0]);
    s_eaLastN = n;
    s_eaSentAt = now;
}

/* ---------------------------------------------------------------- receiver: the copies */

static void __fastcall ea_noop(void *actor) { (void)actor; }

static EaDestroyFn dtor_take(const uint8_t *a)
{
    int i;
    for (i = 0; i < EA_DTORS; i++)
        if (s_dtor[i].actor == a) { EaDestroyFn f = s_dtor[i].orig; s_dtor[i].actor = NULL; return f; }
    return NULL;
}

static void __fastcall ea_destroy(void *actor, void *arg)
{
    EaDestroyFn orig = dtor_take((uint8_t *)actor);
    int i, k;
    if (!orig) orig = (EaDestroyFn)RF4(MS_RVA_Actor_DestroyAndFree);
    puppet_shadow_forget(actor);   /* the shadow list is not emptied while the pool is paused (puppet.h) */
    for (i = 0; i < EA_COPIES; i++) {
        EaCopy *c = &s_cp[i];
        if (!c->used || c->actor != actor) continue;
        for (k = 0; k < c->nkeep; k++) ((EaReleaseFn)RF4(MS_RVA_nsFileArchive_Release))(c->keep[k], 0);
        memset(c, 0, sizeof *c);
    }
    orig(actor, arg);
}

static void dtor_remember(uint8_t *a, EaDestroyFn orig)
{
    int i, slot = -1;
    for (i = 0; i < EA_DTORS; i++) {
        if (s_dtor[i].actor == a) { s_dtor[i].orig = orig; return; }
        if (!s_dtor[i].actor && slot < 0) slot = i;
    }
    if (slot < 0) slot = (int)(mp_tick() % EA_DTORS);   /* full (destroys never seen): that one falls back to the default */
    s_dtor[slot].actor = a;
    s_dtor[slot].orig = orig;
}

/* post-tick of a copy: render sync only (Actor_PostTickEnvironmentalAndStatusDamage +0xA0530 would integrate
 * motion, take map damage and register the body / hit volumes; none of that runs on a copy) */
static void __fastcall ea_posttick(void *actor)
{
    uint8_t *a = (uint8_t *)actor;
    if ((AT(uint32_t, a, A_MISC) & 4) || !AT(void *, a, A_NODE)) return;
    ((EaActorFn)RF4(MS_RVA_Actor_SyncSceneNode))(a);
}

/* (re)assert the inert hooks: no state tick, the render-only post-tick, our destroy, no anim-end callback,
 * exempt from the camera-range cull (Actor_PreTickFrameCleanupAndDecay destroys an out-of-range actor),
 * and an AI script task (none is started for these spawns; defensive) parked */
static void ea_hooks(EaCopy *c)
{
    uint8_t *a = c->actor, *task = AT(uint8_t *, a, A_TASK), *ch, *first;
    int n;
    if (!task) return;
    AT(void *, task, T_TICK) = (void *)ea_noop;            /* non-NULL, or the scheduler skips pre/post too */
    AT(void *, task, T_POST_TICK) = (void *)ea_posttick;
    if (AT(void *, task, T_DESTROY) != (void *)ea_destroy) {
        dtor_remember(a, AT(EaDestroyFn, task, T_DESTROY));
        AT(void *, task, T_DESTROY) = (void *)ea_destroy;
    }
    AT(void *, a, A_CB_ANIM_END) = (void *)ea_noop;
    AT(uint32_t, a, A_CONTROL) |= 0x40;
    /* as companions.c's receiver: status without 0x2 (NPC class), 0x4 (wild), 0x200 (party), 0x4000 and farm /
     * event slot +486 = -1, so Save_SerializePlayerEquipment (+0xAE750, run by Task_MarkForDestruction and
     * Actor_DestroyAndFreeResources) writes nothing (a copy of a villager char would overwrite
     * g_saveBuffer_npcsBlock[char], one with slot >= 0 a farm monster's record), and the trigger-zone code of
     * Actor_PreTickFrameCleanupAndDecay ((status & 0x2A) == 0xA) never fires a map event for it */
    AT(uint32_t, a, A_FLAGS) &= ~(0x2u | 0x4u | 0x200u | 0x4000u);
    AT(int16_t, a, A_SLOT486) = -1;
    for (ch = first = AT(uint8_t *, task, T_FIRST_CHILD), n = 0; ch && n < 64; n++) {
        if (AT(void *, ch, T_TICK) == RF4(MS_RVA_MonsterScript_RunnerTick)) AT(void *, ch, T_TICK) = (void *)ea_noop;
        ch = AT(uint8_t *, ch, T_CHILD_NEXT);
        if (ch == first) break;
    }
}

/* spawn a copy as EventActorMng_Tick spawns the record's actor (+0x1D3772..+0x1D38E7): Actor_SpawnAtPos(g_gameMainTask,
 * char, 0, x, y) with the streaming controller's work +0x30 bit 1 set around it, position, depth 0, room = the player's
 * +0x54, facing, control without 0x100 (and without 0x10 for chars < 48 and 309); no MonsterScript (the record path
 * starts one for 48..253), no level scaling */
static int ea_spawn(EaCopy *c, const EaState *s, int32_t dx)
{
    uint8_t *ctl = RF4V(uint8_t *, MS_RVA_g_npcStreamingController), *w = ctl ? AT(uint8_t *, ctl, T_WORK) : NULL;
    uint8_t *task, *a, *p = player0(), *bs = NULL, *cw = NULL;
    void *slot40 = NULL, *slot48 = NULL;
    int boss = s->char_id >= 200 && s->char_id <= 253, held = 0;
    if (boss) {
        /* Actor_SpawnByCharId's (+0x15B510) boss branch has two side effects outside the actor, undone as
         * companions.c does for a boss companion: the boss BGM (+0x15B63A: BGM_SwitchWithCrossfade and
         * g_currentBossState +200 = its id, only while the maze's "dung" work exists and its +200 is 0; +200 is
         * held nonzero for the call) and KillAggregate_SetOrClearAttacker (+0x9CCD0, called at +0x15C387: the
         * actor goes into g_currentPlayerTaskForCamera +0xE12D68 work +40 / +48; both are put back). Not with
         * the co-op flag 0x1000 (its other branch) or when those bytes differ */
        uint8_t *ct = RF4V(uint8_t *, MS_RVA_g_currentPlayerTaskForCamera);
        if (s_okBossSpawn != 1 || (RF4V(uint32_t, MS_RVA_g_globalGameStateFlags) & 0x1000)) return 0;
        bs = RF4V(uint8_t *, MS_RVA_g_currentBossState);
        cw = ct ? AT(uint8_t *, ct, T_WORK) : NULL;
        slot40 = cw ? AT(void *, cw, 40) : NULL;
        slot48 = cw ? AT(void *, cw, 48) : NULL;
        held = bs && !AT(int32_t, bs, 200);
        if (held) AT(int32_t, bs, 200) = 1;
    }
    if (w) AT(uint32_t, w, 0x30) |= 1;
    task = (uint8_t *)((EaSpawnFn)RF4(MS_RVA_Actor_SpawnAtPos))(RF4V(void *, MS_RVA_g_gameMainTask), s->char_id, 0, s->x + dx, s->y);
    if (w) AT(uint32_t, w, 0x30) &= ~1u;
    if (held) AT(int32_t, bs, 200) = 0;
    if (cw) { AT(void *, cw, 40) = slot40; AT(void *, cw, 48) = slot48; }
    a = task ? AT(uint8_t *, task, T_WORK) : NULL;
    if (!a) return 0;
    c->actor = a;
    AT(int32_t, a, A_X) = s->x + dx;
    AT(int32_t, a, A_Y) = s->y;
    AT(int32_t, a, A_DEPTH) = 0;
    if (p) AT(uint32_t, a, A_ROOM) = AT(uint16_t, p, A_ROOM);
    AT(uint16_t, a, A_FACING) = AT(uint16_t, a, A_FACING_TGT) = s->facing;
    AT(uint32_t, a, A_CONTROL) &= ~0x100u;
    if (s->char_id < 48 || s->char_id == 309) AT(uint32_t, a, A_CONTROL) &= ~0x10u;
    memset(a + A_VEL, 0, 12);
    ea_hooks(c);
    return 1;
}

static void ea_keep_clip(EaCopy *c, uint16_t id)
{
    int i;
    for (i = 0; i < c->nkeep; i++) if (c->keep[i] == id) return;
    if (c->nkeep == EA_KEEP) {
        ((EaReleaseFn)RF4(MS_RVA_nsFileArchive_Release))(c->keep[0], 0);
        memmove(c->keep, c->keep + 1, sizeof c->keep[0] * (EA_KEEP - 1));
        c->nkeep--;
    }
    ((EaLoadFn)RF4(MS_RVA_nsFileArchive_Load))(id, 0x40, 0, 0);
    c->keep[c->nkeep++] = id;
}

/* the stream onto the copy (as monsters.c mir_apply / npcs.c apply_follow) */
static void ea_apply(EaCopy *c, int localScene, int32_t dx)
{
    EaState s;
    uint32_t stampA;
    int br, hide;
    uint8_t *a = c->actor, *node, *spr;
    if (!ea_sample(c->ring, EA_RING, s_src[c->from].play, &s, &stampA, &br)) return;
    memset(a + A_VEL, 0, 12);
    memset(a + A_DRIFT, 0, 8);
    AT(int32_t, a, A_X) = s.x + dx;
    AT(int32_t, a, A_Y) = s.y;
    AT(int32_t, a, A_Z) = s.z;
    AT(int32_t, a, A_DEPTH) = s.depth;
    AT(uint16_t, a, A_FACING) = AT(uint16_t, a, A_FACING_TGT) = s.facing;
    AT(uint16_t, a, A_MODEL_YAW) = s.model_yaw;
    if (s.scale > 0) AT(int32_t, a, A_SCALE) = AT(int32_t, a, A_SCALE + 4) = AT(int32_t, a, A_SCALE + 8) = s.scale;
    hide = (s.flags & EAF_HIDDEN) || localScene;
    if (hide) AT(uint32_t, a, A_CONTROL) |= 4;            /* the sync hides the node (as op 171 with alpha 0) */
    else AT(uint32_t, a, A_CONTROL) &= ~4u;
    spr = AT(uint8_t *, a, A_SPRITE);
    if (spr && (s.flags & EAF_SALPHA))
        AT(uint32_t, spr, SPR_ALPHA) = (AT(uint32_t, spr, SPR_ALPHA) & 0xFFE0FFFFu) | ((uint32_t)(s.salpha & 0x1F) << 16);
    node = AT(uint8_t *, a, A_NODE);
    if (!node || AT(uint32_t, node, N_KIND) != 1) return;  /* a sprite plays its own frame animation */
    if ((s.flags & EAF_ALPHA) && AT(void *, node, N_RES)) {
        float al = s.alpha / 255.0f, d = AT(float, node, N_ALPHA) - al;
        if (AT(int32_t, node, N_ALPHA_SET) != -1 || d > 0.002f || d < -0.002f)
            ((EaAlphaFn)RF4(MS_RVA_SceneNode_SetAlpha))(node, al);
    }
    /* the clip: a received file index is range-checked by nothing in nsFileArchive_Load, so only a real clip
     * file (charmodel_is_clip_file); +0x1D0 owns one reference (take the new one, give back the old) */
    if (s.anim && s.anim < 0x8000 && s.anim != (uint16_t)AT(uint32_t, a, A_ANIM_ID) && AT(void *, a, A_MODEL)
        && charmodel_is_clip_file(s.anim)) {
        uint32_t cur = AT(uint32_t, a, A_ANIM_ID);
        void *arc = ((EaLoadFn)RF4(MS_RVA_nsFileArchive_Load))(s.anim, 0x40, 0, 0);
        if (arc) {
            AT(uint32_t, a, A_ANIM_ID) = s.anim;
            ((EaApplyAnimFn)RF4(MS_RVA_Actor_ApplyAnimArchive))(AT(void *, a, A_MODEL), arc);
            if (cur) ((EaReleaseFn)RF4(MS_RVA_nsFileArchive_Release))((int)cur, 0);
            ea_keep_clip(c, s.anim);
            c->appliedStamp = 0;
        }
    }
    AT(uint32_t, a, A_ANIM_ORD) = s.anim_ord;
    if (s.flags & EAF_LOOP) AT(uint32_t, node, N_FLAGS) |= 4;
    else AT(uint32_t, node, N_FLAGS) &= ~4u;
    {
        float rate = s.rate_q8 / 256.0f;
        if (rate == 0.0f) rate = 1.0f / 1024;              /* the anim tick skips a 0 rate (no new sample) */
        AT(float, node, N_RATE) = rate;
        /* the time while samples bracket the play clock, and once per new sample; between keepalives of an
         * idle actor the clip runs on by itself */
        if (br || stampA != c->appliedStamp) {
            AT(float, node, N_TIME) = ng_clip_time(s.anim_time) - rate;  /* the post-tick's advance lands on anim_time */
            c->appliedStamp = stampA;
        }
    }
}

static void ea_drop(EaCopy *c, const char *why)
{
    if (!c->used || c->released) return;
    if (!c->actor) { memset(c, 0, sizeof *c); return; }
    c->released = 1;
    c->releasedAt = mp_tick();
    if (!actor_gone(c->actor)) ((EaActorFn)RF4(MS_RVA_Task_MarkForDestruction))(c->actor);
    mp_log("monspawn: event-actor copy key %u char %u (player %d) removed (%s)", c->key, c->chr, c->from, why);
}

static void ea_drop_all(const char *why, int touch)
{
    int i;
    for (i = 0; i < EA_COPIES; i++) {
        if (!s_cp[i].used) continue;
        if (touch) ea_drop(&s_cp[i], why);
        else memset(&s_cp[i], 0, sizeof s_cp[i]);   /* (s_dtor keeps the originals for the teardown's destroys) */
    }
}

/* this PC's own event actor list holds a live record of key / char */
static int own_has(uint8_t *mng, uint16_t key, uint16_t chr)
{
    int i;
    for (i = 0; i < rec_count(mng); i++) {
        uint8_t *r = mng + EM_REC * i, *a = rec_raw(mng, i);
        if (a && AT(uint16_t, r, ER_KEY) == key && AT(uint16_t, r, ER_CHAR) == chr && !actor_gone(a)) return 1;
    }
    return 0;
}

void monspawn_on_actors(int from, const uint8_t *msg, int len, int echo)
{
    const MonMsgHdr *h = (const MonMsgHdr *)msg;
    const EaHdr *eh;
    const EaState *st;
    uint32_t now = mp_tick();
    int i, j, n;
    if (s_okEa != 1 || from < 0 || from > 3 || len < (int)(sizeof(MonMsgHdr) + sizeof(EaHdr))) return;
    n = h->count;
    if (n > EA_PER_MSG || len < (int)(sizeof(MonMsgHdr) + sizeof(EaHdr) + n * sizeof(EaState))) return;
    eh = (const EaHdr *)(msg + sizeof(MonMsgHdr));
    st = (const EaState *)(msg + sizeof(MonMsgHdr) + sizeof(EaHdr));
    if (s_src[from].lastRx && (int32_t)(eh->tick - s_src[from].newest) < -600) s_src[from].valid = 0;   /* sender restarted */
    if (!s_src[from].lastRx || (int32_t)(eh->tick - s_src[from].newest) > 0 || !s_src[from].valid) s_src[from].newest = eh->tick;
    s_src[from].lastRx = now ? now : 1;
    for (i = 0; i < n; i++) {
        const EaState *s = &st[i];
        EaCopy *c = NULL, *f = NULL;
        EaRingEnt *r;
        if (!ea_copy_char_ok(s->char_id)) continue;
        for (j = 0; j < EA_COPIES; j++) {
            EaCopy *e = &s_cp[j];
            if (e->used && !e->released && e->key == s->key && e->chr == s->char_id && e->echo == (uint8_t)echo) { c = e; break; }
            if (!e->used && !f) f = e;
        }
        if (c && c->from != from) {
            int fresh = now - s_src[c->from].lastRx < EA_STALE && now - c->lastSeen < EA_STALE;
            if (!ea_take_source(c->from, fresh, from)) continue;
            mp_log("monspawn: event-actor copy key %u char %u now follows player %d (was %d)", c->key, c->chr, from, c->from);
            c->from = (uint8_t)from;
            memset(c->ring, 0, sizeof c->ring);
            c->appliedStamp = 0;
        }
        if (!c) {
            if (!f || ea_blocked(s->key, s->char_id)) continue;
            memset(f, 0, sizeof *f);
            c = f;
            c->used = 1;
            c->from = (uint8_t)from;
            c->echo = (uint8_t)echo;
            c->key = s->key;
            c->chr = s->char_id;
            c->born = now;
        }
        r = &c->ring[c->ringPos++ % EA_RING];
        r->stamp = eh->tick;
        r->have = 1;
        r->s = *s;
        c->lastSeen = now;
    }
    if (!(eh->flags & EAH_FULL)) return;
    for (j = 0; j < EA_COPIES; j++) {
        EaCopy *c = &s_cp[j];
        int listed = 0;
        if (!c->used || c->released || c->from != from || c->echo != (uint8_t)echo) continue;
        for (i = 0; i < n && !listed; i++) listed = st[i].key == c->key && st[i].char_id == c->chr;
        if (ea_full_drops(1, listed)) ea_drop(c, "its scene removed it");
    }
}

/* every tick: the copies (spawn, follow the stream, own copy wins, stale ones go) */
static void ea_copies_tick(uint8_t *mng)
{
    uint32_t now = mp_tick(), gsf = RF4V(uint32_t, MS_RVA_g_globalGameStateFlags);
    uint16_t room = RF4V(uint16_t, MS_RVA_g_currentRoomId);
    int32_t edx = 0;
    int i, localScene, echo = monsters_echo(&edx), settled;
    if (room != s_rxRoom) {
        /* the transition destroyed the old room's actors (their destroys cleared the entries); a survivor goes */
        ea_drop_all("room changed", 1);
        s_rxRoom = room;
        memset(s_block, 0, sizeof s_block);
        s_rxSettle = 0;
    }
    if (player0() && !(gsf & (0x800000u | 0x401000u))) s_rxSettle++;   /* GSF arriving / not in the game */
    settled = s_rxSettle >= EA_SETTLE;
    localScene = mp_local_scene(0);
    for (i = 0; i < 4; i++)
        if (s_src[i].lastRx) { s_src[i].play = ea_play_step(s_src[i].play, s_src[i].valid, s_src[i].newest); s_src[i].valid = 1; }
    for (i = 0; i < EA_COPIES; i++) {
        EaCopy *c = &s_cp[i];
        int32_t dx = c->echo ? edx : 0;
        if (!c->used) continue;
        if (c->released) {
            if (now - c->releasedAt > 600) memset(c, 0, sizeof *c);   /* its destroy was never seen */
            continue;
        }
        if (now - c->lastSeen > EA_STALE) { ea_drop(c, "no longer streamed"); continue; }
        if (c->echo && !echo) { ea_drop(c, "echo off"); continue; }
        if (!c->echo && own_has(mng, c->key, c->chr)) { ea_drop(c, "this PC's own scene has that actor"); continue; }
        if (!c->actor) {
            EaState s;
            uint32_t sa;
            int br;
            if (!ea_spawn_ok(0, settled, localScene) || !ea_sample(c->ring, EA_RING, s_src[c->from].play, &s, &sa, &br)) continue;
            if (!ea_spawn(c, &s, dx)) {
                if (++c->spawnFails >= 3) { ea_block(c->key, c->chr, "could not be spawned"); memset(c, 0, sizeof *c); }
                continue;
            }
            c->spawnedAt = now;
            mp_log("monspawn: event-actor copy key %u char %u of player %d shown%s", c->key, c->chr, c->from, c->echo ? " (echo)" : "");
        }
        if (actor_gone(c->actor)) {   /* the game removed it (not a stream removal: those set released first) */
            c->released = 1;
            c->releasedAt = now;
            if (now - c->spawnedAt < 120) ea_block(c->key, c->chr, "was removed by the game right after its spawn");
            continue;
        }
        ea_hooks(c);
        ea_apply(c, localScene, dx);
    }
}

static void ea_tick(void)
{
    uint8_t *mng;
    if (s_okEa < 0) {
        s_okEa = s_ok == 1 && memcmp(RF4(MS_RVA_SceneNode_SetAlpha), k_setAlpha, sizeof k_setAlpha) == 0
              && memcmp(RF4(MS_RVA_EaSpawnSite), k_eaSite, sizeof k_eaSite) == 0;
        s_okBossSpawn = memcmp(RF4(MS_RVA_BossBgmTest), k_bossBgm, sizeof k_bossBgm) == 0
                     && memcmp(RF4(MS_RVA_BossKillAggregateCall), k_bossAggr, sizeof k_bossAggr) == 0;
        mp_log(s_okEa ? "monspawn: event actors are shown on every PC of the place%s" : "monspawn: event-actor stream off (code bytes differ)%s",
               s_okBossSpawn ? "" : " (no copies of boss chars: Actor_SpawnByCharId's boss branch differs)");
    }
    if (s_okEa != 1) return;
    if (!mp_world_ready() || !(mng = event_mng())) { ea_drop_all(NULL, 0); s_eaLastN = -1; memset(s_src, 0, sizeof s_src); s_rxRoom = 0; return; }
    ea_send_tick(mng);
    ea_copies_tick(mng);
}

void monspawn_world_unloading(void)
{
    ea_drop_all(NULL, 0);
    memset(s_src, 0, sizeof s_src);
    s_eaLastN = -1;
    s_rxRoom = 0;
    s_rxSettle = 0;
}

void monspawn_forget_player(int player)
{
    int i;
    if (player < 0 || player > 3) return;
    for (i = 0; i < EA_COPIES; i++)
        if (s_cp[i].used && !s_cp[i].echo && s_cp[i].from == player) {
            if (mp_world_ready()) ea_drop(&s_cp[i], "the player left");
            else memset(&s_cp[i], 0, sizeof s_cp[i]);
        }
    memset(&s_src[player], 0, sizeof s_src[player]);
}

void monspawn_tick(void)
{
    uint8_t *gm, *mng;
    int role;
    if (s_ok < 0) {
        s_ok = memcmp(RF4(MS_RVA_EventActorMng_Tick), k_emTick, sizeof k_emTick) == 0;
        if (s_ok) mp_log("monspawn: scene-spawned monsters are shared");
        else mp_fault_disabled("monspawn", "scene-spawned monsters", "EventActorMng_Tick differs; scene-spawned monsters stay per PC");
    }
    if (!s_ok) return;
    ea_tick();   /* v11: event actors for everyone (independent of the place role) */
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
    if (mp_local_scene(1)) s_sceneAt = mp_tick();
    if (role == R_AUTH) {
        auth_keep(gm);
        if (mp_map_others() > 0) auth_insert(gm, mng);
    } else if (role == R_MIRROR) {
        monsters_event_tick();
        /* this PC's town-event / quest / story scene spawned a fight here: its PC must simulate it */
        /* barrierkeep: or its own scene's fight that only this PC has (a trap chest it opened) */
        if (mp_map_others() > 0 && (monspawn_scene_fight(1) || orphan_fight(mng))) monsters_want_place();
    }
}
