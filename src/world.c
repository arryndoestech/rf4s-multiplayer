/* world.c - live refresh of the shared world. DESIGN.md section 5 has the details, section 20 every address.
 *
 * 1. Map objects. The region engine writes received bytes into memory; the game's live objects on
 *    the current map are built from those bytes only when the map loads. world_write_hook notes
 *    which elements changed (it runs before the engine's memcpy, so it sees old and new bytes);
 *    world_tick then does what the game's own code does after it changes the same bytes:
 *    - crop_tiles: Crop_FinalizeTickResolve (runtime fields: stage, water, flags, soil link) for every
 *      changed tile, and on the displayed field the sprite and hit link: MapEntity_RecomputeTileLink
 *      (creates them) or Crop_FinalizeWriteState (re-resolves the sprite); FarmTile_DestroyAndClear
 *      for a tile that became empty. Rocks, stumps, weeds and branches on the farm fields are tiles.
 *    - field_objects: the per-map object records (u16: bit 0 used, bits 1..10 room, bits 11..15 hits
 *      left) behind the dynamic tiles of non-field maps (g_currentMapTiles +224, count +9, tile +16
 *      -> record). A record destroyed elsewhere destroys the local tile; fewer hits left lowers it.
 *      After a full snapshot on a guest, and on any PC when the daily reset clears the records of
 *      objects on display, the map's forage objects are built again from the records (as a map load).
 *    - entity_registry: placed furniture (64 x {u16 room|0x8000, u16 item, u16 x, u16 y}). Each
 *      "furniture" actor despawns itself when its record loses 0x8000 and rewrites the record's
 *      room/x/y from its own position every frame, so a new record needs a visual
 *      (TileObject_SpawnFurnitureVisualTask), a moved one needs its actor moved, and a record that
 *      left this room or changed item needs its actor removed.
 *    - allocation (1e): crop tiles (tilling, the host's daily debris) and furniture-registry slots
 *      are host-arbitrated: a guest allocates from a small pool of entries the host reserved for it
 *      (WA_REQ / WA_GRANT), the host skips reserved entries; new field_objects records start at a
 *      room-hashed index, so different rooms do not take the same record.
 *    - field work: on a guest in a session, barn monsters' tool hits and the weather's field effects
 *      (rain watering, storm debris, ore erosion) do nothing; the host's do the work.
 * 2. Loaded villagers and monsters carry their 100-byte record in stats+416 and write it back on
 *    despawn (Save_SerializePlayerEquipment, called by Task_MarkForDestruction). A synced record for
 *    an actor that is loaded here is copied into that actor, so the write-back carries it.
 * 3. Day change. On a guest in a session the world part of a day change does not run on its own:
 *    the three Day_OnAdvance call sites run only the per-player part (Sleep_RestPlayerAndVillagers)
 *    and the guest's NPC schedules are refreshed once the host's snapshot arrives; the calendar's
 *    callback dispatch skips crop growth and the hourly farm debris roll. On
 *    the host, a day change during play (not in a bed) calls mp_host_day_advanced().
 * 4. Town events. Request word bit 0x4 ("a town event was started") must equal REG_SUBEV_NOW != 0;
 *    the host repairs a disagreement that persists for 3 s while no scene runs.
 * 4b. Story chapter cache. g_storyProgressFlag9bit is the game's copy of REG_MAIN_SCENARIO; the sync
 *    writes the flag only, so after another player's chapter arrived the copy stayed old until a local
 *    scene ended. In a session, while no scene runs here, a flag that differs from the copy is copied
 *    into it, as the game does at a scene's end.
 * 5. Puzzle switches. Every dungeon puzzle keeps its lasting state in zone-2 game flags (shared), and
 *    the doors, walls, blocks, pillars and barriers re-read their flag every frame. The floor switches
 *    (MOBJ 46 / 63, Object_TickInteractiveFlagSyncAndScriptTrigger) are the exception: a hold-down
 *    one (f9 = 0) is written back every frame by every PC on the room from ITS OWN touch, so one
 *    player standing on it and the other PC releasing it fought over the flag. Each PC now tells
 *    the others which hold-down switches its player stands on (M_WOBJ WO_TOUCH), and the wrapped tick
 *    counts a switch another player on this place stands on as touched; the switch sprite frame and
 *    its scene latch follow the flag. */
#include <windows.h>
#include <stdint.h>
#include <string.h>
#include "rf4s.h"
#include "patch.h"
#include "state_sync.h"
#include "world.h"
#include "wobj_logic.h"

/* ---- RF4S.exe (RVAs) ---- */
#define RVA_g_currentMapTiles          0xE95D50   /* "ffarm" task work */
#define RVA_g_mapEntityRegistry        0xE95D60   /* 64 x 8 B */
#define RVA_g_inputSuppressedFlag      0xE94FD3   /* u8 */
#define RVA_g_villagerTable            0xE9C490   /* g_gameGlobalsSlotTable.entries[0] -> NpcFriendshipEntry_t*[48] */
#define RVA_g_farmMonsterMng           0xE9ABE0   /* ptr; +256: 11 x slot work*, slot +0 = Actor_t* */
#define RVA_g_npcBonusRecords          0xE729B0   /* 27 x 100 B (npc_bonus) */
#define RVA_g_monsterBonusRecords      0xE7343C   /* 200 x 100 B (monster_bonus) */
#define RVA_g_requestWord              0xE9AC50   /* u16, slot 0 of g_npcDailyRequestArray */
#define RVA_g_storyProgressFlag9bit    0xE94F70   /* u32, cached REG_MAIN_SCENARIO (game flag bits 0..8) */
#define RVA_str_furniture              0x4E5528   /* "furniture", the furniture actor's task name */

#define RVA_FarmTile_DestroyAndClear   0x190BD0   /* (tile) */
#define RVA_FarmTile_QueueSpriteRelease 0x1905A0  /* FarmTile_QueueSpriteForDeferredRelease(tile) */
#define RVA_Crop_FinalizeTickResolve   0x190C00   /* (tile) */
#define RVA_Crop_FinalizeWriteState    0x1908C0   /* (tile) */
#define RVA_MapEntity_RecomputeTileLink 0x190190  /* (tile): creates the sprite (+32) and hit link (+56) */
#define RVA_SpawnFurnitureVisualTask   0x191670   /* TileObject_SpawnFurnitureVisualTask(slot, item, x, y) -> actor */
#define RVA_Effect_DirtClouds          0x191F30   /* Effect_SpawnSixRandomScatteredDirtCloudsAroundActor(actor) */
#define RVA_Task_MarkForDestruction    0xA17A0    /* (actor) */
#define RVA_Actor_TickPendingDestroy   0xA1850    /* the tick a dying actor's task runs */
#define RVA_Day_OnAdvance              0x85A60
#define RVA_DaySite_TimeAdvance        0x85815    /* E8 in Calendar_TimeAdvance: the clock passed 6:00 in play */
#define RVA_DaySite_Sleep1             0x85D54    /* E8 in Save_SnapshotCalendarAndFriendship (Player_SleepInBed) */
#define RVA_DaySite_Sleep2             0x85D6C    /* E8, same function, no-bottom-HUD branch */
#define RVA_Day_RefreshNpcSchedules    0x226B40
#define RVA_Sleep_RestPlayerAndVillagers 0x1679F0
#define RVA_GameFlags_ReadField        0x1D74B0   /* (int *out, char buf_sel, int bit, int width) */
#define RVA_CalCall_6am                0x19BF28   /* mov rcx,[rdi+8]; call rax - 6:00 table (work +0xC8) */
#define RVA_CalCall_Hourly             0x19BF49   /* same, hourly table (work +0x48) */
#define RVA_Crop_AdvanceAllTilesForSleep 0x185F50 /* 6:00 callback: crop growth */
#define RVA_Calendar_DayRefreshMonsterFarm 0x1808D0 /* 6:00 callback: farm-monster day of chores */
#define RVA_Map_RollAndRespawnDaily    0x184DF0   /* hourly callback: farm debris roll */
#define RVA_TillSite_ForceSpawn        0x189FEB   /* E8 Map_ForceSpawnAtFirstFreeSlot in Tool_TillGroundAndSpawnSoilTile88 */
#define RVA_Map_ForceSpawnAtFirstFreeSlot 0x1878A0 /* (field, sub_id, x, y) -> 1 spawned */
#define RVA_Map_PopulateEntitySlot     0x1876F0   /* (tile, field, sub_id, x, y) */
#define RVA_Tile_GetAttrAt             0x1933D0   /* (tile_x, tile_y) -> map ATTR cell */
#define RVA_DailySite_ForceSpawn       0x186C7A   /* E8 Map_ForceSpawnAtFirstFreeSlot in Map_SpawnDailyRandomEntities */
#define RVA_TileObject_AddToActiveTable 0x191360  /* TileObject_AddToActiveTableAtTile(item, ctx, x, y) -> 1 added */
#define RVA_GiveSite_Script            0x21AE07   /* E8 it, in Script_VMOp_TryGiveTileObjectAndPlayDrop */
#define RVA_GiveSite_Wedding           0x22913D   /* E8 it, in Marriage_FinalizeOnceAndBroadcastWedding */
#define RVA_Map_HandleSpecialTrigger   0x187A00   /* Map_HandleSpecialTriggerEntity(type, mobj cfg): forage objects */
#define RVA_ObjSite_SpawnAll           0x140017   /* E8 it, in Map_SpawnAllEntities (map load) */
#define RVA_ObjSite_Sprite             0x15250B   /* E9 it (tail jump), in Sprite_PlaceFromTransformStruct */
#define RVA_ObjSite_Script             0x21406E   /* E8 it, in ScriptVMOp_SpawnMapEntityByTypeIdDispatchTable */
#define RVA_TileObject_ApplyToolHit    0x18A7D0   /* (tile, actor, tool, effect, hitter, field, seed) */
#define RVA_MonsterSweep_ToolHitSite   0x1807EB   /* E8 TileObject_ApplyToolHit in FarmMonster_TickFieldSweepToolUse */
#define RVA_Weather_TickFieldEffects   0x19E780   /* Weather_TickFieldEffects_RainWaterStormDebris(weather, tick) */
#define RVA_WeatherSite_TimeAndWind    0x19D9C5   /* E8 in Weather_TimeAndWindTick */
#define RVA_WeatherSite_TaskTick       0x19E015   /* E8 in WeatherTask_Tick */

#define RVA_Actor_RecomputeStats       0xB0180    /* (actor): derived stats from template + record + equipment; keeps HP/RP */
#define GF_REG_SUBEV_NOW   162
#define GF_REG_MAIN_SCENARIO 0                    /* width 9 */
#define GSF_NO_PLAYER      0x401000u

/* g_currentMapTiles work */
#define MT_FIELD_INDEX     4      /* i16 displayed field, -1 none */
#define MT_FLAGS           6      /* u16 bit 0: tiles on display */
#define MT_DYN_COUNT       9      /* u8 dynamic tiles in use (+10: u8 forage roll counter) */
#define MT_KTH             11     /* u8 forage spawners placed so far (the k-th record of the room) */
#define MT_FIELD_TILES     72     /* 9 x ptr -> 76 x 64 B */
#define MT_OBJ_RECORDS     216    /* ptr -> 512 x u16 */
#define MT_DYN_TILES       224    /* ptr -> 32 x 64 B */
#define FIELDS             9
#define FIELD_TILES        76
#define TILE_SIZE          64
#define TILE_SYNCED        12
#define TILE_RECORD        16     /* dynamic tile: -> object record */
#define TILE_SPRITE        32
#define TILE_HITLINK       56
#define TILE_FIELD         47
#define SPRITE_FADE        964    /* u32, bits 16..20 alpha level (Map_PopulateEntitySlot starts it at 1) */
#define OBJ_RECORDS        512

/* g_currentMapTask work (Map_SpawnAllEntities) */
#define MAPWORK_MOBJ_COUNT 652    /* i16 MOBJ records */
#define MAPWORK_MOBJ_PTRS  280    /* int32_t *[]: 64-byte MOBJ records, dword 0 = type */

/* furniture actor */
#define FURN_SLOT          560    /* u16 registry slot */
#define FURN_CHAR          8      /* item + 2048 */
#define ACTOR_HELD_ENTITY  0x108  /* the player's carried actor */
#define ACTOR_FLAGS16      16     /* bit 0x200000: carriable object */

/* loaded NPCs / monsters */
#define ACTOR_CHAR_ID      8
#define ACTOR_FARM_SLOT    486    /* i16, >= 0 for a barn monster */
#define ACTOR_FLAGS572     572    /* bit 0x8000: no record write-back */
#define REC_BYTES          100
#define NPC_RECORDS        27
#define MON_RECORDS        200

#define TILES_PER_FRAME    24

typedef void     (__fastcall *TileFn)(void *tile);
typedef char     (__fastcall *TileResolveFn)(void *tile);
typedef uint8_t *(__fastcall *SpawnFurnFn)(int16_t slot, uint16_t item, int16_t x, int16_t y);
typedef void     (__fastcall *ActorFn)(void *actor);
typedef void     (__fastcall *Fn4)(uint64_t a, uint64_t b, uint64_t c, uint64_t d);
typedef void     (__fastcall *Fn2)(uint64_t a, void *b);
typedef uint64_t (__fastcall *Fn0)(void);
typedef char     (__fastcall *ReadFieldFn)(int *out, char sel, int bit, int width);
typedef void     (__fastcall *CalCbFn)(void *ctx);
typedef uint64_t (__fastcall *TillSpawnFn)(int16_t field, int16_t sub, int16_t x, int16_t y);
typedef uint64_t (__fastcall *PopulateFn)(void *tile, int field, int16_t sub, int16_t x, int16_t y);
typedef uint32_t (__fastcall *AttrFn)(int x, int y);
typedef uint64_t (__fastcall *ToolHitFn)(int *tile, void *actor, int16_t tool, int16_t effect, void *hitter,
                                         int field, uint16_t seed);
typedef void     (__fastcall *WeatherFieldFn)(void *weather, int tick);
typedef char     (__fastcall *AddTableFn)(uint16_t item, int ctx, int x, int y);
typedef uint64_t (__fastcall *SpecialTriggerFn)(uint16_t type, void *cfg);

static int s_rgCrop = -1, s_rgObj = -1, s_rgReg = -1, s_rgNpcRec = -1, s_rgMonRec = -1;
static int s_installed, s_furnOk;

static uint8_t  s_cropDirty[FIELDS][FIELD_TILES];   /* 1 changed, 2 kind or place changed (new sprite), 3 an empty tile filled */
static int      s_cropPending;
static uint8_t  s_objDirty[OBJ_RECORDS];
static int      s_objPending;
static int      s_forageRespawn;       /* build the map's forage objects again from the records (1b) */
static uint8_t  s_regDirty[64];
static int      s_regPending;
static uint8_t  s_npcDirty[NPC_RECORDS], s_monDirty[MON_RECORDS];
static int      s_recPending;

static int      s_dayPending;          /* guest: a day change waits for the host's snapshot */
static uint32_t s_dayPendingSince;
static int      s_hostDayPending;      /* host: tell mp.c once the day's callbacks have run */
static uint32_t s_hostDaySince;
static int      s_sessionSeen;
static uint32_t s_eventBadSince;
static int      s_eventBad;

/* ------------------------------------------------------------------ helpers */

int mp_world_ready(void);   /* mp.c */
static int guest_in_session(void) { return !mp_is_host() && mp_session_running(); }

static uint8_t *map_tiles(void) { return RF4V(uint8_t *, RVA_g_currentMapTiles); }

/* The map is in place: no fade-out (GSF_FADE, set by MapTransition_TickFadeOutWait_StopAudioAndAdvance
 * +0x879E0), no arrival (GSF_ARRIVING), and no transition child pending. Between
 * MapTransition_TickFadeOutWait2_SpawnChildAndFadeIn (+0x87AA0: clears GSF_FADE, sets main-task
 * work +16 = 1 and spawns the next scene) and MapTransition_TickChildWait_RecreateFadeAndContinue
 * (+0x87B60: waits for work +16 == 0, then sets GSF_FADE again) neither flag is up while the next
 * map or screen loads, so work +16 closes that gap. Fail-open if it ever stays up in the field. */
static int map_settled(void)
{
    static uint32_t busySince;
    static int busyLogged;
    uint32_t gsf = RF4V(uint32_t, RVA_g_globalGameStateFlags);
    uint8_t *mt = RF4V(uint8_t *, RVA_g_gameMainTask), *w;
    if (!mt || !RF4V(void *, RVA_g_currentMapTask) || !map_tiles() || (gsf & (GSF_ARRIVING | GSF_FADE))) return 0;
    if ((w = *(uint8_t **)(mt + TASK_WORK_BUFFER)) != NULL && w[MAINWORK_CHILD_BUSY]) {
        if (!busySince) busySince = mp_tick() | 1;
        if (mp_tick() - busySince < 1800) return 0;
        if (!busyLogged) { busyLogged = 1; mp_log("world: main-task transition byte stayed set for 30 s in the field; ignoring it"); }
        return 1;
    }
    busySince = 0;
    return 1;
}

/* The room the game files objects under right now (TileObject_AddToActiveTableAtTile's rule). */
static int context_room(void)
{
    uint8_t *mt = RF4V(uint8_t *, RVA_g_gameMainTask), *w;
    if (RF4V(uint8_t, RVA_g_inputSuppressedFlag)) return -1;
    if (mt && (w = *(uint8_t **)(mt + TASK_WORK_BUFFER)) && (*(uint32_t *)(w + 8) & 2)) return -1;
    return RF4V(uint16_t, RVA_g_currentRoomId);
}

static int task_alive(uint8_t *task)
{
    return task && !(*(uint32_t *)(task + TASK_FLAGS) & 0x100)
        && *(void **)(task + 0x38) != RF4(RVA_Actor_TickPendingDestroy);
}

static int actor_alive(uint8_t *actor)
{
    return actor && task_alive(*(uint8_t **)(actor + ACTOR_TASK)) && *(void **)(actor + ACTOR_STATS);
}

static uint8_t *player_actor(void)
{
    if (RF4V(uint32_t, RVA_g_globalGameStateFlags) & GSF_NO_PLAYER) return NULL;
    return ((uint8_t **)RF4(RVA_g_playerActor))[0];
}

/* ------------------------------------------------------------------ write hook */

static int differs(const void *a, const void *b, uint32_t n) { return memcmp(a, b, n) != 0; }

static void note_crop(uint32_t off, const uint8_t *dst, const uint8_t *src, uint32_t len)
{
    uint32_t f = off / (FIELD_TILES * TILE_SYNCED), t = off % (FIELD_TILES * TILE_SYNCED) / TILE_SYNCED;
    uint32_t eo = off % TILE_SYNCED, i;
    uint8_t mark = 1;
    if (f >= FIELDS || !differs(dst, src, len)) return;
    for (i = 0; i < len; i++) {
        uint32_t b = eo + i;
        if (dst[i] == src[i]) continue;
        if (b == 0 && !(dst[i] & 0x7F) && (src[i] & 0x7F)) mark = 3;                  /* an empty tile filled */
        else if (((b == 0 && ((dst[i] ^ src[i]) & 0x7F)) || (b >= 9 && b <= 11)) && mark < 2) mark = 2;   /* kind, place */
    }
    if (mark > s_cropDirty[f][t]) s_cropDirty[f][t] = mark;
    s_cropPending = 1;
}

static void note_units(uint8_t *dirty, uint32_t count, uint32_t unit, int *pending,
                       uint32_t off, const uint8_t *dst, const uint8_t *src, uint32_t len)
{
    uint32_t i;
    for (i = 0; i < len; i++)
        if (dst[i] != src[i] && (off + i) / unit < count) { dirty[(off + i) / unit] = 1; *pending = 1; }
}

int world_write_hook(void *ctx, int region, uint32_t off, void *dst, const void *src, uint32_t len)
{
    const uint8_t *d = (const uint8_t *)dst, *s = (const uint8_t *)src;
    (void)ctx;
    if (!s_installed || !dst || !src || !len) return 0;
    if (region == s_rgCrop) note_crop(off, d, s, len);
    else if (region == s_rgObj) note_units(s_objDirty, OBJ_RECORDS, 2, &s_objPending, off, d, s, len);
    else if (region == s_rgReg) note_units(s_regDirty, 64, 8, &s_regPending, off, d, s, len);
    else if (region == s_rgNpcRec) note_units(s_npcDirty, NPC_RECORDS, REC_BYTES, &s_recPending, off, d, s, len);
    else if (region == s_rgMonRec) note_units(s_monDirty, MON_RECORDS, REC_BYTES, &s_recPending, off, d, s, len);
    return 0;
}

/* ------------------------------------------------------------------ 1a. crop / debris tiles */

/* An empty tile the sync filled gets the runtime part Map_PopulateEntitySlot (+0x1876F0) gives a new
 * tile: +12..+63 zeroed (the synced +0..+11 stay), +47 = field. FarmTile_DestroyAndClear (+0x190BD0)
 * leaves an emptied tile with the dword +42 = 0x40000000, i.e. +45 = 0x40, and Crop_FinalizeTickResolve
 * keeps +45 bits 6..7. FarmFieldTask_UpdateHudAndObjectSprites (+0x18F740, the field task's tick)
 * skips every tile with +45 >= 0x40: no per-frame sprite position (+80/+84 = tile place - map task
 * work +44/+48, the camera scroll that MapTask_Tick +0x1925F0 hands to
 * Map_UpdateBackgroundTilePositions), no culling, no hit-link registration. So a sprite that
 * MapEntity_RecomputeTileLink built for such a tile kept the screen position it got at creation and
 * moved with the camera (the tilled patch "stuck in the middle of the screen" on the other PC). */
static int s_cropReinit, s_cropReinitMarked;
static void reinit_tile(uint8_t *tile, int f)
{
    if (tile[45] & 0xC0) s_cropReinitMarked++;
    s_cropReinit++;
    ((TileFn)RF4(RVA_FarmTile_QueueSpriteRelease))(tile);   /* nulls +32 / +56 (none on an emptied tile) */
    memset(tile + TILE_SYNCED, 0, TILE_SIZE - TILE_SYNCED);
    tile[TILE_FIELD] = (uint8_t)f;
}

static void refresh_tile(uint8_t *hdr, int f, uint8_t *tile, int mark)
{
    int shown = (*(uint16_t *)(hdr + MT_FLAGS) & 1) && *(int16_t *)(hdr + MT_FIELD_INDEX) == f;
    if (!(tile[0] & 0x7F)) {                 /* emptied (harvested, destroyed) */
        ((TileFn)RF4(RVA_FarmTile_DestroyAndClear))(tile);
        return;
    }
    if (mark == 3) reinit_tile(tile, f);
    tile[TILE_FIELD] = (uint8_t)f;           /* what the loader sets before its resolve */
    if (mark >= 2 && shown) ((TileFn)RF4(RVA_FarmTile_QueueSpriteRelease))(tile);
    ((TileResolveFn)RF4(RVA_Crop_FinalizeTickResolve))(tile);
    if (!shown) return;                      /* Scene_RebuildFarmTileDisplay builds it on entry */
    if (!*(void **)(tile + TILE_SPRITE) || !*(void **)(tile + TILE_HITLINK)) {
        uint8_t *spr;
        ((TileFn)RF4(RVA_MapEntity_RecomputeTileLink))(tile);
        if ((spr = *(uint8_t **)(tile + TILE_SPRITE)) != NULL)   /* fade in, as Map_PopulateEntitySlot */
            *(uint32_t *)(spr + SPRITE_FADE) = (*(uint32_t *)(spr + SPRITE_FADE) & 0xFFE1FFFF) | 0x10000;
    } else {
        ((TileFn)RF4(RVA_Crop_FinalizeWriteState))(tile);
    }
}

static void tick_crops(void)
{
    uint8_t *hdr = map_tiles();
    int f, t, done = 0, left = 0;
    if (!s_cropPending || !hdr) return;
    for (f = 0; f < FIELDS; f++) {
        uint8_t *tiles = *(uint8_t **)(hdr + MT_FIELD_TILES + 8 * f);
        for (t = 0; t < FIELD_TILES; t++) {
            if (!s_cropDirty[f][t]) continue;
            if (done >= TILES_PER_FRAME) { left = 1; break; }
            if (tiles) refresh_tile(hdr, f, tiles + TILE_SIZE * t, s_cropDirty[f][t]);
            s_cropDirty[f][t] = 0;
            done++;
        }
        if (left) break;
    }
    s_cropPending = left;
    if (s_cropReinit) {
        mp_log("world: %d crop tile(s) filled by the sync got new-tile runtime fields (%d had the empty-slot mark +45 0x40)",
               s_cropReinit, s_cropReinitMarked);
        s_cropReinit = s_cropReinitMarked = 0;
    }
}

/* ------------------------------------------------------------------ 1e. host-arbitrated allocation */

/* Crop tiles and furniture-registry slots are handed out "first free" by every PC on its own; two
 * PCs allocating in one sync window take the same entry and host_wins keeps one of them (a tilled
 * patch or a delivered piece of furniture disappears). The host owns the allocation: a guest keeps a
 * small pool of entries the host reserved for it (refilled by WA_REQ / WA_GRANT, renewed every
 * WP_RENEW frames), allocates only from that pool, and the host skips every entry reserved for a
 * guest in its own allocations. A reservation ends when the host sees the entry filled (the guest's
 * bytes arrived), when the guest no longer lists it (after WP_GRACE, its bytes may still be in
 * flight), or when its lease runs out. Guests fill from the pool's low end, the host grants from
 * the list's high end and takes its own from the low end. */
#define WP_TILE_POOL   10     /* tiles of the field this guest stands on (a charged hoe tills up to 9 at once) */
#define WP_REG_POOL    2      /* registry slots, kept while synced */
#define WP_REG_FIRST   4      /* TileObject_AddToActiveTableAtTile scans slots 4..63 */
#define WP_LEASE       3600   /* host: a grant expires after 60 s without renewal */
#define WP_RENEW       1200   /* guest: renew every 20 s */
#define WP_GRACE       600    /* host: an entry the guest no longer lists stays reserved 10 s */
#define WP_RETRY       300    /* guest: re-ask after 5 s without an answer */
#define WP_TILE_KEEP   2      /* host: never reserve the last free tiles of a field */
#define WP_REG_KEEP    4      /* ... nor the last free registry slots */
#define REG_MARK       0xFFFFu   /* temporary "active, room 0x7FFF" registry low word */
#define OBJ_MARK       0xFFFFu   /* temporary "used, room 0x3FF" object record */

static struct { uint8_t owner; uint32_t until; } s_resv[WP_COUNT][FIELD_TILES];   /* host; owner = guest peer */
static struct { uint8_t idx[WA_MAX]; int n; uint8_t seq; int pending, holdsAny; uint32_t sentAt, grantAt; } s_pool[WP_COUNT];   /* guest */

static int pool_size(int p) { return p == WP_REGISTRY ? 64 : FIELD_TILES; }

static uint8_t *field_tiles(int f)
{
    uint8_t *hdr = map_tiles();
    return (hdr && f >= 0 && f < FIELDS) ? *(uint8_t **)(hdr + MT_FIELD_TILES + 8 * f) : NULL;
}

/* -1 unknown (no live list), 0 used, 1 free */
static int entry_free(int p, int i)
{
    if (p == WP_REGISTRY) {
        uint32_t *reg = (uint32_t *)RF4(RVA_g_mapEntityRegistry);
        return i >= WP_REG_FIRST && i < 64 && !(reg[2 * i] & 0x8000);
    } else {
        uint8_t *t = field_tiles(p);
        if (!t) return -1;
        return i >= 0 && i < FIELD_TILES && !(t[TILE_SIZE * i] & 0x7F);
    }
}

static int reserved_for_other(int p, int i, int me)
{
    return s_resv[p][i].owner && s_resv[p][i].owner != me && (int32_t)(s_resv[p][i].until - mp_tick()) > 0;
}

static void pool_remove(int p, int k)
{
    s_pool[p].n--;
    memmove(s_pool[p].idx + k, s_pool[p].idx + k + 1, (size_t)(s_pool[p].n - k));
}

/* Guest: the lowest pool entry of p that is still free here (removed from the pool), else -1. */
static int pool_take(int p)
{
    int k, best = -1;
    for (k = 0; k < s_pool[p].n; k++)
        if (entry_free(p, s_pool[p].idx[k]) == 1 && (best < 0 || s_pool[p].idx[k] < s_pool[p].idx[best])) best = k;
    if (best < 0) return -1;
    k = s_pool[p].idx[best];
    pool_remove(p, best);
    return k;
}

static void log_pool_empty(int p)
{
    static uint32_t last;
    if (mp_tick() - last < 60) return;
    last = mp_tick();
    mp_log("world: no host-reserved %s left; allocating from the far end (may collide)", p == WP_REGISTRY ? "registry slot" : "tile");
}

static void send_req(int p, int want)
{
    MsgWorldAlloc m;
    memset(&m, 0, sizeof m);
    m.type = M_WALLOC; m.op = WA_REQ; m.seq = ++s_pool[p].seq; m.pool = (uint8_t)p; m.want = (uint8_t)want;
    m.n = (uint8_t)s_pool[p].n;
    memcpy(m.idx, s_pool[p].idx, (size_t)s_pool[p].n);
    mp_world_send(0, &m, sizeof m);
}

static int guest_want(int p)
{
    uint8_t *hdr = map_tiles();
    if (!guest_in_session()) return 0;
    if (p == WP_REGISTRY) return WP_REG_POOL;
    return (hdr && *(int16_t *)(hdr + MT_FIELD_INDEX) == p && field_tiles(p)) ? WP_TILE_POOL : 0;
}

static void tick_pools_guest(void)
{
    uint32_t now = mp_tick();
    int p, k;
    if (mp_is_host() || now % 10) return;
    for (p = 0; p < WP_COUNT; p++) {
        int want = guest_want(p);
        for (k = s_pool[p].n - 1; k >= 0; k--)
            if (entry_free(p, s_pool[p].idx[k]) == 0) pool_remove(p, k);   /* filled by someone (synced) */
        if (!want) {
            if (s_pool[p].holdsAny && guest_in_session()) send_req(p, 0);  /* give the rest back */
            s_pool[p].n = 0; s_pool[p].pending = 0; s_pool[p].holdsAny = 0;
            continue;
        }
        if (s_pool[p].pending && now - s_pool[p].sentAt < WP_RETRY) continue;
        if ((s_pool[p].n < want && (!s_pool[p].holdsAny || now - s_pool[p].grantAt >= 120)) || now - s_pool[p].grantAt > WP_RENEW) {
            send_req(p, want);
            s_pool[p].pending = 1; s_pool[p].sentAt = now; s_pool[p].holdsAny = 1;
        }
    }
}

/* Host: an answer to one guest request. */
static void host_on_req(int g, const MsgWorldAlloc *m)
{
    MsgWorldAlloc r;
    uint8_t lists[FIELD_TILES];
    uint32_t now = mp_tick();
    int p = m->pool, size = pool_size(p), i, k, have = 0, freeUnres = 0, keep;
    if (p >= WP_COUNT || g < 1 || g > 3) return;
    memset(lists, 0, sizeof lists);
    for (k = 0; k < m->n && k < WA_MAX; k++) if (m->idx[k] < size) lists[m->idx[k]] = 1;
    memset(&r, 0, sizeof r);
    r.type = M_WALLOC; r.op = WA_GRANT; r.seq = m->seq; r.pool = (uint8_t)p;
    for (i = 0; i < size; i++) {
        int fr = entry_free(p, i);
        if (s_resv[p][i].owner == g) {
            if (lists[i] && fr == 1 && m->want && have < WA_MAX) {      /* still the guest's: renew */
                s_resv[p][i].until = now + WP_LEASE;
                r.idx[have++] = (uint8_t)i;
            } else if (lists[i] || fr == 0) {
                s_resv[p][i].owner = 0;                                  /* given back, or filled */
            } else if ((int32_t)(s_resv[p][i].until - (now + WP_GRACE)) > 0) {
                s_resv[p][i].until = now + WP_GRACE;                     /* used: its bytes are on their way */
            }
        } else if (lists[i] && fr == 1 && m->want && have < WA_MAX && !reserved_for_other(p, i, g)) {
            s_resv[p][i].owner = (uint8_t)g;                             /* lease lapsed here; still free */
            s_resv[p][i].until = now + WP_LEASE;
            r.idx[have++] = (uint8_t)i;
        }
    }
    if (!m->want) return;                                                /* a release gets no answer */
    for (i = 0; i < size; i++) if (entry_free(p, i) == 1 && !reserved_for_other(p, i, 0)) freeUnres++;
    keep = p == WP_REGISTRY ? WP_REG_KEEP : WP_TILE_KEEP;
    for (i = size - 1; i >= (p == WP_REGISTRY ? WP_REG_FIRST : 0) && have < m->want && have < WA_MAX && freeUnres > keep; i--) {
        if (entry_free(p, i) != 1 || reserved_for_other(p, i, 0)) continue;
        s_resv[p][i].owner = (uint8_t)g;
        s_resv[p][i].until = now + WP_LEASE;
        r.idx[have++] = (uint8_t)i;
        freeUnres--;
    }
    r.n = (uint8_t)have;
    mp_world_send(g, &r, sizeof r);
}

static void guest_on_grant(const MsgWorldAlloc *m)
{
    int p = m->pool, k;
    if (p >= WP_COUNT || m->seq != s_pool[p].seq) return;                /* an answer to an older request */
    s_pool[p].n = 0;
    for (k = 0; k < m->n && k < WA_MAX; k++)
        if (entry_free(p, m->idx[k]) == 1) s_pool[p].idx[s_pool[p].n++] = m->idx[k];
    s_pool[p].pending = 0;
    s_pool[p].grantAt = mp_tick();
}

static void tick_pools_host(void)
{
    uint32_t now = mp_tick();
    int p, i;
    if (!mp_is_host() || now % 30) return;
    for (p = 0; p < WP_COUNT; p++)
        for (i = 0; i < pool_size(p); i++) {
            if (!s_resv[p][i].owner) continue;
            if (entry_free(p, i) == 0 || (int32_t)(now - s_resv[p][i].until) > 0) s_resv[p][i].owner = 0;
        }
}

static void on_touch(int peer, const MsgWorldObj *m);
static void on_hazard(int peer, const MsgWorldObj *m);
static void sw_forget(int peer);

int world_on_message(int peer, const uint8_t *msg, int len)
{
    const MsgWorldAlloc *m = (const MsgWorldAlloc *)msg;
    if (len >= 2 && msg[0] == M_WOBJ && msg[1] == WO_TOUCH) {   /* the produce kinds are barnsync.c's */
        if (len >= (int)sizeof(MsgWorldObj) && s_installed) on_touch(peer, (const MsgWorldObj *)msg);
        return 1;
    }
    if (len >= 2 && msg[0] == M_WOBJ && msg[1] == WO_HAZARD) {
        if (len >= (int)sizeof(MsgWorldObj) && s_installed) on_hazard(peer, (const MsgWorldObj *)msg);
        return 1;
    }
    if (len < 1 || msg[0] != M_WALLOC) return 0;
    if (len < (int)sizeof *m || !s_installed) return 1;
    if (mp_is_host() && m->op == WA_REQ) host_on_req(peer, m);
    else if (!mp_is_host() && m->op == WA_GRANT) guest_on_grant(m);
    return 1;
}

void chests_player_left(int peer);   /* chests.c */

void world_player_left(int peer)
{
    int p, i, n = 0;
    if (peer < 1 || peer > 3) return;
    for (p = 0; p < WP_COUNT; p++)
        for (i = 0; i < FIELD_TILES; i++)
            if (s_resv[p][i].owner == peer) { s_resv[p][i].owner = 0; n++; }
    if (n) mp_log("world: %d reservation(s) of player %d freed", n, peer + 1);
    sw_forget(peer);
    chests_player_left(peer);   /* chests.c: the map objects it held are free again (DESIGN section 5 "Liftable map objects") */
}

/* Tilling (and the host's daily debris) take the FIRST free tile of the field
 * (Map_ForceSpawnAtFirstFreeSlot). A guest in a session takes the lowest tile of its pool for that
 * field (fallback: the last free tile); the host takes the first free tile no guest holds. Same gate
 * as the original: on the displayed field the spot needs map ATTR bit 0x20. */
static uint64_t till_alloc(int16_t field, int16_t sub, int16_t x, int16_t y, int asGuest)
{
    uint8_t *hdr = map_tiles(), *tiles;
    int i = -1;
    if (!hdr || field < 0 || field >= FIELDS) return 0;
    if (*(int16_t *)(hdr + MT_FIELD_INDEX) == field && !(((AttrFn)RF4(RVA_Tile_GetAttrAt))(x >> 3, y >> 3) & 0x20))
        return 0;
    if (!(tiles = *(uint8_t **)(hdr + MT_FIELD_TILES + 8 * field))) return 0;
    if (asGuest) {
        if ((i = pool_take(field)) < 0) {
            /* just arrived on the field: the first grant is one round trip away; the far end of the
             * list is where the host grants the other guests' pools, so wait a second instead */
            if (s_pool[field].pending && mp_tick() - s_pool[field].sentAt < 60) return 0;
            log_pool_empty(field);
            for (i = FIELD_TILES - 1; i >= 0 && (tiles[TILE_SIZE * i] & 0x7F); i--) ;
        }
    } else {
        for (i = 0; i < FIELD_TILES && ((tiles[TILE_SIZE * i] & 0x7F) || reserved_for_other(field, i, 0)); i++) ;
        if (i >= FIELD_TILES) i = -1;
    }
    if (i < 0) return 0;
    ((PopulateFn)RF4(RVA_Map_PopulateEntitySlot))(tiles + TILE_SIZE * i, field, sub, x, y);
    return 1;
}

static uint64_t __fastcall till_spawn_hook(int16_t field, int16_t sub, int16_t x, int16_t y)
{
    if (guest_in_session()) return till_alloc(field, sub, x, y, 1);
    if (mp_is_host() && mp_session_running()) return till_alloc(field, sub, x, y, 0);
    return ((TillSpawnFn)RF4(RVA_Map_ForceSpawnAtFirstFreeSlot))(field, sub, x, y);
}

static uint64_t __fastcall daily_spawn_hook(int16_t field, int16_t sub, int16_t x, int16_t y)
{
    if (mp_is_host() && mp_session_running()) return till_alloc(field, sub, x, y, 0);
    return ((TillSpawnFn)RF4(RVA_Map_ForceSpawnAtFirstFreeSlot))(field, sub, x, y);
}

/* TileObject_AddToActiveTableAtTile takes the first registry slot 4..63 without 0x8000. To make it
 * take slot `want`, the free slots before it are marked active with room 0x7FFF for the duration of
 * the call (TileObject_CountActiveInContext only counts real rooms, so its cap of 16 is unchanged),
 * then put back. Nothing else runs in between (game thread, no sync collect inside the call). */
static char __fastcall give_tile_object_hook(uint16_t item, int ctx, int x, int y)
{
    AddTableFn orig = (AddTableFn)RF4(RVA_TileObject_AddToActiveTable);
    uint32_t *reg = (uint32_t *)RF4(RVA_g_mapEntityRegistry), saved[64];
    uint8_t marked[64];
    int want = -1, i, fromPool = 0, asGuest = guest_in_session();
    char r;
    if (item == 328 || (!asGuest && !(mp_is_host() && mp_session_running()))) return orig(item, ctx, x, y);  /* 328 reuses the 327 slot */
    if (asGuest) {
        if ((want = pool_take(WP_REGISTRY)) >= 0) fromPool = 1;
        else {
            log_pool_empty(WP_REGISTRY);
            for (want = 63; want >= WP_REG_FIRST && (reg[2 * want] & 0x8000); want--) ;
        }
    } else {
        for (want = WP_REG_FIRST; want < 64 && ((reg[2 * want] & 0x8000) || reserved_for_other(WP_REGISTRY, want, 0)); want++) ;
        if (want >= 64) { mp_log("world: every free furniture slot is reserved by a guest; not added"); return 0; }
    }
    if (want < WP_REG_FIRST) return orig(item, ctx, x, y);   /* no free slot: the original says so */
    memset(marked, 0, sizeof marked);
    for (i = WP_REG_FIRST; i < want; i++)
        if (!(reg[2 * i] & 0x8000)) { saved[i] = reg[2 * i]; reg[2 * i] = (reg[2 * i] & 0xFFFF0000u) | REG_MARK; marked[i] = 1; }
    r = orig(item, ctx, x, y);
    for (i = WP_REG_FIRST; i < want; i++) if (marked[i] && (reg[2 * i] & 0xFFFF) == REG_MARK) reg[2 * i] = saved[i];
    if (!r && fromPool && s_pool[WP_REGISTRY].n < WA_MAX) s_pool[WP_REGISTRY].idx[s_pool[WP_REGISTRY].n++] = (uint8_t)want;
    if (r) mp_log("world: furniture %u added in registry slot %d (%s)", item, want, asGuest ? (fromPool ? "host-reserved" : "fallback") : "host");
    return r;
}

/* Map_HandleSpecialTriggerEntity binds the k-th forage spawner of a room (map work +11) to the k-th
 * object record of that room, or, the first time today, to the FIRST free record. Two PCs entering
 * two different new rooms in one sync window take the same record (the loser's object is detached,
 * section 1b). In a session the first record is taken from a room-hashed start instead: two PCs
 * entering the SAME room still pick the same records (same bytes, no conflict), different rooms
 * start far apart. Free records before the start are marked "used by room 0x3FF" during the call.
 * Records stay ascending within a room (the k-th lookup walks the table in order); when nothing is
 * free from the start up, the original runs unchanged. */
static int obj_start(uint16_t room) { return (int)(((room * 2654435761u) >> 20) % 448u); }

static uint64_t __fastcall obj_spawn_hook(uint16_t type, void *cfg)
{
    SpecialTriggerFn orig = (SpecialTriggerFn)RF4(RVA_Map_HandleSpecialTrigger);
    uint8_t *hdr = map_tiles();
    uint16_t *rec, room, saved[OBJ_RECORDS];
    static uint8_t marked[OBJ_RECORDS];
    int i, have = 0, want = -1;
    uint64_t r;
    if (!mp_session_running() || type >= 9 || !hdr || !(rec = *(uint16_t **)(hdr + MT_OBJ_RECORDS))) return orig(type, cfg);
    room = *(uint16_t *)(hdr + 2) & 0x3FF;
    if (room == 0x3FF) return orig(type, cfg);
    for (i = 0; i < OBJ_RECORDS; i++) if ((rec[i] & 1) && ((rec[i] >> 1) & 0x3FF) == room) have++;
    if (have > hdr[11]) return orig(type, cfg);                   /* its record exists: no allocation */
    for (i = obj_start(room); i < OBJ_RECORDS; i++) if (!(rec[i] & 1)) { want = i; break; }
    if (want < 0) return orig(type, cfg);
    for (i = 0; i < want; i++)
        if (!(rec[i] & 1)) { saved[i] = rec[i]; rec[i] = (uint16_t)OBJ_MARK; marked[i] = 1; }
    r = orig(type, cfg);
    for (i = 0; i < want; i++)
        if (marked[i]) { if (rec[i] == (uint16_t)OBJ_MARK) rec[i] = saved[i]; marked[i] = 0; }
    return r;
}

/* ------------------------------------------------------------------ 1d. field work by monsters and weather */

/* Barn monsters (and anything else on the farm-work roster) work the fields through ONE call:
 * FarmMonster_TickFieldSweepToolUse -> TileObject_ApplyToolHit (clear tools 7/8/9, plant 2, water 3,
 * harvest 5; the harvest ships into the bin inside the non-player branch of
 * Tile_ResolvePickupAndAwardItem_FishingAndGeneric, and the seed price is paid only when the call
 * returns nonzero). On a guest in a session the call reports "nothing done": the monster still walks
 * to each tile, plays its tool animation and moves its cursor on, but no tile, bin or gold changes;
 * the host's monsters do the work and it arrives through the region sync. The player's own tool
 * hits use other call sites and are untouched. */
static uint64_t __fastcall monster_toolhit_hook(int *tile, void *actor, int16_t tool, int16_t effect,
                                                void *hitter, int field, uint16_t seed)
{
    if (guest_in_session()) return 0;
    return ((ToolHitFn)RF4(RVA_TileObject_ApplyToolHit))(tile, actor, tool, effect, hitter, field, seed);
}

/* Weather_TickFieldEffects_RainWaterStormDebris: rain waters random farm tiles, storms scatter debris
 * and erode ore, all on the gameplay RNG. Every PC would do it with its own rolls (twice the storm
 * debris); on a guest in a session only the host's weather works the fields. */
static void __fastcall weather_field_hook(void *weather, int tick)
{
    if (guest_in_session()) return;
    ((WeatherFieldFn)RF4(RVA_Weather_TickFieldEffects))(weather, tick);
}

/* ------------------------------------------------------------------ 1b. map objects (non-field maps) */

/* The forage objects of the map on display, built again from the object records: what a map load
 * does for them. Scene_RebuildFarmTileDisplay (+0x187FC0) releases every dynamic tile's sprite and
 * hit link (FarmTile_QueueSpriteForDeferredRelease) and zeroes map work +9 (tiles in use), +10 (roll
 * counter) and +11 (k-th record counter); Map_SpawnAllEntities (+0x13FE70) then hands each MOBJ record
 * of the map task's work (+652 u16 count, +280 record pointers, 64 bytes each, copied) with a type
 * below 9 to Map_HandleSpecialTriggerEntity (here through obj_spawn_hook, so new records start at the
 * room-hashed index). Only Map_HandleSpecialTriggerEntity fills the dynamic tiles. The rolls use the
 * daily seed and save/restore g_mmixRandomState, so every PC builds the same objects from the same
 * records: an object whose record says "destroyed today" stays away, a fresh day's records (cleared
 * by the host's Crop_AdvanceAllTilesForSleep) bring every object of the new day back. */
static int respawn_forage(void)
{
    uint8_t *hdr = map_tiles(), *mtask = RF4V(uint8_t *, RVA_g_currentMapTask), *mw, *dyn;
    int i, n, spawners = 0, made = 0;
    if (!hdr || !mtask || !(mw = *(uint8_t **)(mtask + TASK_WORK_BUFFER)) || !(dyn = *(uint8_t **)(hdr + MT_DYN_TILES))
        || !*(uint16_t **)(hdr + MT_OBJ_RECORDS) || (*(uint16_t *)(hdr + 2) & 0x3FF) == 0x3FF) return -1;
    if ((uint16_t)(RF4V(uint16_t, RVA_g_currentRoomId) - 442) <= 11) return -1;   /* maze floors: Dungeon_PopulateRoomDoorsAndPortals places more */
    n = *(int16_t *)(mw + MAPWORK_MOBJ_COUNT);
    for (i = 0; i < n; i++) {
        int32_t *r = *(int32_t **)(mw + MAPWORK_MOBJ_PTRS + 8 * i);
        if (r && (uint16_t)r[0] < 9) spawners++;
    }
    if (!spawners) return -1;
    for (i = 0; i < hdr[MT_DYN_COUNT] && i < 32; i++) ((TileFn)RF4(RVA_FarmTile_QueueSpriteRelease))(dyn + TILE_SIZE * i);
    *(uint16_t *)(hdr + MT_DYN_COUNT) = 0;   /* +9 and +10 */
    hdr[MT_KTH] = 0;
    for (i = 0; i < n; i++) {
        int32_t *r = *(int32_t **)(mw + MAPWORK_MOBJ_PTRS + 8 * i), cfg[16];
        if (!r || (uint16_t)r[0] >= 9) continue;
        memcpy(cfg, r, sizeof cfg);
        if (obj_spawn_hook((uint16_t)cfg[0], cfg)) made++;
    }
    return made;
}

/* Every 30 frames: a live forage tile whose record lost its "used" bit means the records were reset
 * for a new day while this map is up (the host's Crop_AdvanceAllTilesForSleep at 6:00, or a full
 * snapshot carrying it). Such a tile no longer writes its pickup or hits into a record
 * (Tile_ResolvePickupAndAwardItem_FishingAndGeneric +0x189D78 only writes a used record), so nothing
 * would sync until the map reloads: the map's objects are built again for the new day instead. */
static int forage_records_reset(void)
{
    uint8_t *hdr = map_tiles(), *dyn;
    uint16_t *rec;
    int i;
    if (!hdr || !(dyn = *(uint8_t **)(hdr + MT_DYN_TILES)) || !(rec = *(uint16_t **)(hdr + MT_OBJ_RECORDS))) return 0;
    for (i = 0; i < hdr[MT_DYN_COUNT] && i < 32; i++) {
        uint8_t *tile = dyn + TILE_SIZE * i;
        uint16_t *r = *(uint16_t **)(tile + TILE_RECORD);
        if ((tile[0] & 0x7F) && r >= rec && r < rec + OBJ_RECORDS && !(*r & 1)) return 1;
    }
    return 0;
}

static void tick_forage_respawn(void)
{
    int made;
    if (!mp_session_running() || RF4V(void *, RVA_g_currentScene)) return;
    if (!s_forageRespawn && (mp_tick() % 30 || !forage_records_reset())) return;
    s_forageRespawn = 0;
    s_objPending = 0;                        /* the rebuild reads every record as it is now */
    memset(s_objDirty, 0, sizeof s_objDirty);
    if ((made = respawn_forage()) >= 0) mp_log("world: forage objects of room %d built again from the records (%d)", RF4V(uint16_t, RVA_g_currentRoomId), made);
}

static void tick_objects(void)
{
    uint8_t *hdr = map_tiles(), *dyn;
    uint16_t *rec;
    int i, n, room = RF4V(uint16_t, RVA_g_currentRoomId);
    if (!s_objPending || !hdr) return;
    s_objPending = 0;
    rec = *(uint16_t **)(hdr + MT_OBJ_RECORDS);
    dyn = *(uint8_t **)(hdr + MT_DYN_TILES);
    n = hdr[MT_DYN_COUNT];
    if (!rec || !dyn) { memset(s_objDirty, 0, sizeof s_objDirty); return; }
    for (i = 0; i < n && i < 32; i++) {
        uint8_t *tile = dyn + TILE_SIZE * i;
        uint16_t *r = *(uint16_t **)(tile + TILE_RECORD), v;
        int k;
        if (!(tile[0] & 0x7F) || !r || r < rec || r >= rec + OBJ_RECORDS) continue;
        k = (int)(r - rec);
        if (!s_objDirty[k]) continue;
        v = *r;
        if (!(v & 1)) { s_forageRespawn = 1; continue; }     /* cleared (a new day): the map's objects are built again */
        if (((v >> 1) & 0x3FF) != room) {                    /* the record now belongs to another map */
            *(uint16_t **)(tile + TILE_RECORD) = NULL;       /* stop this tile writing into it */
            mp_log("world: object record %d was reused for room %d; local object detached", k, (v >> 1) & 0x3FF);
        } else if (v < 0x800) {                              /* destroyed elsewhere */
            ((TileFn)RF4(RVA_FarmTile_DestroyAndClear))(tile);
        } else if ((v >> 11) < tile[8]) {                    /* hit elsewhere: fewer hits left */
            tile[8] = (uint8_t)(v >> 11);
        }
    }
    memset(s_objDirty, 0, sizeof s_objDirty);
}

/* ------------------------------------------------------------------ 1c. placed furniture */

/* The live "furniture" actors of registry slot k (direct children of the game main task). */
static int find_furniture(int k, uint8_t **out, int max)
{
    uint8_t *root = RF4V(uint8_t *, RVA_g_gameMainTask), *first, *t;
    int n = 0, guard = 0;
    if (!root || !(first = *(uint8_t **)(root + TASK_FIRST_CHILD))) return 0;
    t = first;
    do {
        uint8_t *w = *(uint8_t **)(t + TASK_WORK_BUFFER);
        if (*(const char **)t == (const char *)RF4(RVA_str_furniture) && w && task_alive(t)
            && *(uint16_t *)(w + FURN_SLOT) == k) {
            if (n < max) out[n] = w;
            n++;
        }
        t = *(uint8_t **)(t + TASK_CHILD_NEXT);
    } while (t && t != first && ++guard < 8192);
    return n;
}

static void remove_furniture(uint8_t *actor)
{
    ((ActorFn)RF4(RVA_Effect_DirtClouds))(actor);
    ((ActorFn)RF4(RVA_Task_MarkForDestruction))(actor);
}

static void tick_furniture(void)
{
    uint32_t *reg = (uint32_t *)RF4(RVA_g_mapEntityRegistry);
    uint8_t *pl = player_actor(), *held = pl ? *(uint8_t **)(pl + ACTOR_HELD_ENTITY) : NULL;
    int k, room = context_room();
    if (!s_regPending || !s_furnOk) return;
    s_regPending = 0;
    for (k = 0; k < 64; k++) {
        uint8_t *a[4];
        int n, i, active, want;
        uint16_t lo, item, x, y;
        if (!s_regDirty[k]) continue;
        s_regDirty[k] = 0;
        if (held && (*(uint32_t *)(held + ACTOR_FLAGS16) & 0x200000) && *(uint16_t *)(held + FURN_SLOT) == k)
            continue;                                        /* this player is carrying it */
        lo = (uint16_t)reg[2 * k]; item = (uint16_t)(reg[2 * k] >> 16);
        x = (uint16_t)reg[2 * k + 1]; y = (uint16_t)(reg[2 * k + 1] >> 16);
        active = (lo & 0x8000) != 0;
        want = active && room >= 0 && (lo & 0x7FFF) == room;
        n = find_furniture(k, a, 4);
        for (i = 1; i < n && i < 4; i++) remove_furniture(a[i]);   /* never more than one */
        if (n && (!want || *(uint32_t *)(a[0] + FURN_CHAR) != (uint32_t)item + 2048u)) {
            remove_furniture(a[0]);
            n = 0;
        }
        if (!want) continue;
        if (!n) {
            uint8_t *w = ((SpawnFurnFn)RF4(RVA_SpawnFurnitureVisualTask))((int16_t)k, item, (int16_t)x, (int16_t)y);
            if (w) ((ActorFn)RF4(RVA_Effect_DirtClouds))(w);
        } else if ((*(int32_t *)(a[0] + ACTOR_X) >> 12) != x || (*(int32_t *)(a[0] + ACTOR_Y) >> 12) != y) {
            *(int32_t *)(a[0] + ACTOR_X) = (int32_t)x << 12;
            *(int32_t *)(a[0] + ACTOR_Y) = (int32_t)y << 12;
        }
    }
}

/* ------------------------------------------------------------------ 2. loaded villagers / monsters */

/* The record into stats+416 and the two live values Save_SerializePlayerEquipment takes back from
 * stats+0/+4 (HP, RP Q12). Then Actor_RecomputeStats (+0xB0180) rebuilds every derived stat the way
 * the game does after a level-up or a food buff: Actor_LoadBaseStatsFromTemplate copies the record's
 * base HP/RP/ATK.. (stats+420.. -> stats+8..), adds the tamed-monster bonuses (farm slot +486) and
 * the NPC equipment, and restores HP/RP unchanged; so HP and RP are clamped to the new maxima here.
 * Without it the HP cap stayed at record+4 (no barn-level bonus) until the actor respawned. */
static int s_recomputeOk = -1;
static void push_record(uint8_t *actor, const uint8_t *rec)
{
    uint8_t *st = *(uint8_t **)(actor + ACTOR_STATS);
    int32_t hp, rp, hpMax, rpMax;
    if (!st) return;
    memcpy(st + STATS_RECORD, rec, REC_BYTES);
    *(uint32_t *)(st + 0) = *(const uint32_t *)(rec + 0);
    *(uint32_t *)(st + 8) = *(const uint32_t *)(rec + 4);
    *(uint32_t *)(st + 4) = (uint32_t)*(const uint16_t *)(rec + 8) << 12;
    if (s_recomputeOk < 0) {
        static const uint8_t head[] = { 0x48, 0x8B, 0xC4, 0x53, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x81, 0xEC };
        s_recomputeOk = !memcmp(RF4(RVA_Actor_RecomputeStats), head, sizeof head);
        if (!s_recomputeOk) mp_log("world: Actor_RecomputeStats has unexpected bytes; record pushes keep stale derived stats");
    }
    if (s_recomputeOk) ((ActorFn)RF4(RVA_Actor_RecomputeStats))(actor);
    hp = *(int32_t *)(st + 0); rp = *(int32_t *)(st + 4);
    hpMax = *(int32_t *)(st + 8); rpMax = *(int32_t *)(st + 12);
    if (hpMax > 0 && hp > hpMax) *(int32_t *)(st + 0) = hpMax;
    if (rpMax > 0 && rp > (rpMax << 12)) *(int32_t *)(st + 4) = rpMax << 12;
}

static int writes_back(uint8_t *actor)
{
    return !(*(uint32_t *)(actor + ACTOR_FLAGS16) & 1) && !(*(uint32_t *)(actor + ACTOR_FLAGS572) & 0x8000);
}

static void tick_records(void)
{
    uint8_t **vt = RF4V(uint8_t **, RVA_g_villagerTable), *mng = RF4V(uint8_t *, RVA_g_farmMonsterMng);
    uint8_t **party = (uint8_t **)RF4(RVA_g_playerActor);
    int i, j;
    if (!s_recPending) return;
    s_recPending = 0;
    for (i = 1; i < NPC_RECORDS; i++) {
        uint8_t *e, *a;
        if (!s_npcDirty[i]) continue;
        s_npcDirty[i] = 0;
        if (!vt || !(e = vt[i]) || !(a = *(uint8_t **)(e + 64)) || !actor_alive(a)) continue;
        if (*(int32_t *)(a + ACTOR_CHAR_ID) != i || !(*(uint32_t *)(a + ACTOR_FLAGS16) & 2)
            || *(int16_t *)(a + ACTOR_FARM_SLOT) >= 0 || !writes_back(a)) continue;
        push_record(a, (const uint8_t *)RF4(RVA_g_npcBonusRecords) + REC_BYTES * i);
    }
    for (i = 0; i < MON_RECORDS; i++) {
        uint8_t *cand[13];
        int nc = 0;
        if (!s_monDirty[i]) continue;
        s_monDirty[i] = 0;
        if (mng)
            for (j = 0; j < 11; j++) {
                uint8_t *slot = *(uint8_t **)(mng + 256 + 8 * j);
                if (slot && *(uint8_t **)slot) cand[nc++] = *(uint8_t **)slot;
            }
        if (party[1]) cand[nc++] = party[1];
        if (party[2]) cand[nc++] = party[2];
        for (j = 0; j < nc; j++) {
            uint8_t *a = cand[j];
            if (actor_alive(a) && *(int16_t *)(a + ACTOR_FARM_SLOT) == i && writes_back(a))
                push_record(a, (const uint8_t *)RF4(RVA_g_monsterBonusRecords) + REC_BYTES * i);
        }
    }
}

/* ------------------------------------------------------------------ 3. day change */

static void refresh_schedules(const char *why)
{
    ((Fn2)RF4(RVA_Day_RefreshNpcSchedules))(0, NULL);
    mp_log("world: NPC schedules refreshed for the new day (%s)", why);
}

/* The guest's part of Day_OnAdvance (+0x85A60) when the host's day is the world's: only the
 * per-player overnight work (all-nighter counter, cold/fatigue rolls, the sleeping XP); villager
 * healing in it is the same on every PC. Everything else arrives with the host's snapshot. */
static void guest_day(const char *where)
{
    uint8_t *mt = RF4V(uint8_t *, RVA_g_gameMainTask), *w;
    if (!(RF4V(uint32_t, RVA_g_globalGameStateFlags) & 0x40000)) {
        ((Fn0)RF4(RVA_Sleep_RestPlayerAndVillagers))();
        if (mt && (w = *(uint8_t **)(mt + TASK_WORK_BUFFER))) *(uint32_t *)(w + 8) &= ~1u;   /* Day_OnAdvance's tail */
    }
    s_dayPending = 1;
    s_dayPendingSince = mp_tick();
    mp_log("world: day change (%s) left to the host; waiting for its world", where);
}

static void __fastcall day_hook_play(uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    if (guest_in_session()) { guest_day("clock"); return; }
    ((Fn4)RF4(RVA_Day_OnAdvance))(a, b, c, d);
    if (mp_is_host() && mp_session_running()) {
        s_hostDayPending = 1;
        s_hostDaySince = mp_tick();
        mp_log("world: the host's day changed during play; the new day goes out shortly");
    }
}

static void __fastcall day_hook_sleep(uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    if (guest_in_session()) { guest_day("night"); return; }   /* the host's morning brings the world */
    ((Fn4)RF4(RVA_Day_OnAdvance))(a, b, c, d);
}

/* Calendar_FastForwardForSleep's two callback loops (6:00 and hourly) go through here.
 * Calendar_OnDayBoundary_RefreshMonsterFarm (6:00, ctx = the 27-entry farm-work roster) is NOT
 * skipped on a guest: it runs each roster entry's FarmMonster_TickFarmWorkStateMachine from its
 * time (entry +56) to the end of the day and then sets +56 = 0. Skipping it left +56 at the end of
 * the previous day, so the guest's barn monsters stood still the whole next day. Everything it
 * writes on a guest is local: the monster_table bytes it touches are per-PC (k_monsterTableOwn) and
 * the one tool-hit call returns 0 (monster_toolhit_hook). */
static void __fastcall cal_dispatch(void *ctx, void *fn)
{
    if (guest_in_session() && (fn == RF4(RVA_Crop_AdvanceAllTilesForSleep)
                               || fn == RF4(RVA_Map_RollAndRespawnDaily))) {
        static void *lastFn;
        static uint32_t lastAt;
        if (fn != lastFn || mp_tick() - lastAt > 600)
            mp_log("world: calendar callback +%X left to the host", (unsigned)((uint8_t *)fn - g_base));
        lastFn = fn; lastAt = mp_tick();
        return;
    }
    ((CalCbFn)fn)(ctx);
}

/* mov rcx,[rdi+8]; call rax  ->  call thunk; nop.  thunk: mov rcx,[rdi+8]; mov rdx,rax; mov rax,imm64; jmp rax */
static int patch_cal_call(uint32_t rva, const char *what)
{
    static const uint8_t expect[6] = { 0x48, 0x8B, 0x4F, 0x08, 0xFF, 0xD0 };
    uint8_t with[6], *t;
    int32_t rel;
    if (memcmp(g_base + rva, expect, 6)) { mp_log("world: %s at +%X: unexpected bytes; skipped", what, rva); return 0; }
    if (!(t = exec_alloc(32))) return 0;
    t[0] = 0x48; t[1] = 0x8B; t[2] = 0x4F; t[3] = 0x08;          /* mov rcx,[rdi+8] */
    t[4] = 0x48; t[5] = 0x89; t[6] = 0xC2;                       /* mov rdx,rax */
    t[7] = 0x48; t[8] = 0xB8; *(uint64_t *)(t + 9) = (uint64_t)(uintptr_t)cal_dispatch;
    t[17] = 0xFF; t[18] = 0xE0;                                  /* jmp rax */
    rel = (int32_t)(t - (g_base + rva + 5));
    with[0] = 0xE8; memcpy(with + 1, &rel, 4); with[5] = 0x90;
    return patch_bytes(rva, expect, with, 6, what);
}

static void tick_day(void)
{
    if (s_hostDayPending && mp_tick() - s_hostDaySince >= 30) {
        s_hostDayPending = 0;
        if (mp_is_host() && mp_session_running()) mp_host_day_advanced();
    }
    if (s_dayPending) {
        if (!mp_world_ready()) s_dayPending = 0;   /* no world to refresh (its next load builds them) */
        else if (!guest_in_session()) { s_dayPending = 0; refresh_schedules("session ended"); }
        else if (mp_tick() - s_dayPendingSince > 1800) { s_dayPending = 0; refresh_schedules("no host snapshot in 30 s"); }
    }
}

void world_on_full_applied(void)
{
    if (s_dayPending) { s_dayPending = 0; refresh_schedules("host snapshot"); }
    s_forageRespawn = 1;   /* the map's forage objects as the host's records say (1b) */
}

/* ------------------------------------------------------------------ 4. town-event bit */

static void tick_event_bit(void)
{
    uint16_t *word = (uint16_t *)RF4(RVA_g_requestWord);
    int now = 0, started, running;
    if (mp_session_running()) s_sessionSeen = 1;
    if (!mp_is_host() || !s_sessionSeen || mp_tick() % 30) return;
    if (!RF4V(void *, RVA_g_gameFlagsBuffer) || RF4V(void *, RVA_g_currentScene)
        || (RF4V(uint32_t, RVA_g_globalGameStateFlags) & GSF_NO_PLAYER)) { s_eventBad = 0; return; }
    if (!((ReadFieldFn)RF4(RVA_GameFlags_ReadField))(&now, 0, GF_REG_SUBEV_NOW, 9)) return;
    started = (*word & 4) != 0;
    running = now != 0;
    if (started == running) { s_eventBad = 0; return; }
    if (!s_eventBad) { s_eventBad = 1; s_eventBadSince = mp_tick(); return; }
    if (mp_tick() - s_eventBadSince < 180) return;
    s_eventBad = 0;
    if (running) *word |= 4; else *word &= (uint16_t)~4;
    mp_log("world: town-event bit repaired (REG_SUBEV_NOW %d, bit 0x4 now %s)", now, running ? "set" : "clear");
}

/* ------------------------------------------------------------------ 4b. story chapter cache */

/* g_storyProgressFlag9bit (+0xE94F70) is a cached copy of REG_MAIN_SCENARIO. Writers: op 651
 * Script_VMOp_AdvanceStoryProgressMax (+0x21DB10: flag and copy together), the loaders
 * (rf3BackupLoadDataApply +0x7FF57, Game_BeginNewGame +0x887FE), and the re-reads at a scene's end
 * (NpcAi_FinalizeEventAndPostTick: GameFlags_ReadField(0, 0, 9) then +0x1F6394) and in
 * World_DispatchInteractionEvent / Schedule_RefreshKeyNpcs. Its readers include the eat trigger
 * (Player_TickConsumeHeldItemAndApplyEffect +0x173692: chapter 9 queues game event 18, the Clorica
 * apple pie), shop tiers, item and rune drops, damage and the save menu. The sync writes only the flag,
 * so a chapter another player reached was seen here by scripts but not by those readers until a scene of
 * this PC ended (the apple pie: eating at chapter 9 queued nothing while the copy still said 8). In a
 * session, with no scene of this PC running (a scene's own EVAL writes are re-read at its end) and a
 * player in the world (op 651 reads the flag only then), the copy follows the flag. */
static void tick_story_cache(void)
{
    int now = 0;
    uint32_t *cache = (uint32_t *)RF4(RVA_g_storyProgressFlag9bit);
    if (!mp_session_running() || !mp_world_ready() || !RF4V(void *, RVA_g_gameFlagsBuffer)
        || (RF4V(uint32_t, RVA_g_globalGameStateFlags) & GSF_NO_PLAYER) || mp_local_scene(1)) return;
    if (!((ReadFieldFn)RF4(RVA_GameFlags_ReadField))(&now, 0, GF_REG_MAIN_SCENARIO, 9) || (uint32_t)now == *cache) return;
    mp_log("world: story chapter %u arrived (the cached chapter was %u)", (unsigned)now, *cache);
    *cache = (uint32_t)now;
}

/* ------------------------------------------------------------------ 5. puzzle switches */

/* MOBJ type 46 (Actor_InitFlagGatedInteractiveObject +0x14CB40, model 15218 "floor_switch") and
 * type 63 (Actor_InitFlagGatedToggleSwitch +0x14CD40: the same, then mode +579 = 1; every shipped one
 * is an invisible zone). Gate flag = zone-2 id stats +320 (MOBJ f13). The collision widget actor +232
 * has the touch handler Object_OnInteractSetOrClearGameFlag (+0x14D070, widget +152: type 46 SETS a
 * clear flag, type 63 CLEARS a set one, SFX 0x10000E7) and widget +140 bit 0x8 = touched this frame
 * (HitTask_Tick +0x243260: Renderer_SortDrawListsAndBuildPrefixSum +0x243110 clears 0x4 | 0x8 at
 * +0x2431E7, the pair pass sets 0x20000000, which becomes 0x8). The tick
 * Object_TickInteractiveFlagSyncAndScriptTrigger (+0x14CE30), every frame:
 *   touched:   fire map scene 1024 + f10 (+577) once (latch +578) and show sprite frame 1;
 *   untouched: if f9 (+576) = 0 ("hold-down") and the flag is in its pressed state (46: set, 63:
 *              clear), latch +578 = 0, write the flag back (46: clear, 63: set) and show frame 0.
 * Remote puppets have no body volumes, so another player standing on a hold-down switch never
 * touches it here: this PC wrote it back every frame and the shared flag flipped between the PCs
 * (doors, walls 263, blocks 295 and Sechs pillars flickered). And a stay-down switch (f9 = 1) another
 * player pressed kept frame 0 and latch 0 here (only a local touch or the init binds frame 1 and sets
 * the latch), so touching it again ran its scene (an ambush) a second time.
 * The two init slots of g_mapObjTypeInitTable (+0x4CF530, 8 B per MOBJ type, as chests.c wraps 44 / 53)
 * are wrapped; each switch task tick is then sw_tick, which counts a hold-down switch another player
 * on this place stands on (WO_TOUCH) as touched: the handler flag write here (no sound), the touch
 * bit for the duration of the original tick (its scene latch held, the scene is the presser's), and
 * afterwards the sprite frame and a stay-down switch latch follow the flag (wo_switch_frame). */
#define RVA_g_mapObjTypeInitTable   0x4CF530
#define RVA_Init_FlagSwitch         0x14CB40   /* Actor_InitFlagGatedInteractiveObject (slot 46) */
#define RVA_Init_ToggleSwitch       0x14CD40   /* Actor_InitFlagGatedToggleSwitch (slot 63) */
#define RVA_FlagSwitch_Tick         0x14CE30   /* Object_TickInteractiveFlagSyncAndScriptTrigger */
#define RVA_Sprite_UseAnimFrame     0x193B0    /* IDB: BusInstance_SoLoud__vslot_002 (ICF-folded getter, xor al,al): which bind call */
#define RVA_Sprite_BindAnimationFrame 0x1B8030 /* (sprite, 0, frame, 0) */
#define RVA_Sprite_BindFrameTexture 0x1B7D90   /* (sprite, 0, frame, 0) */
#define GF_ZONE2_BITS      (832 * 8)
#define SW_SPRITE          40     /* actor +0x28 mcsprite: +0 u32 kind (2), +160 frame set, +188 u32 frame shown */
#define SW_WIDGET          232    /* actor +0xE8: collision widget */
#define SW_HOLD            576    /* f9: 0 = hold-down */
#define SW_SCENE           577    /* f10 */
#define SW_LATCH           578    /* the scene fired */
#define SW_MODE            579    /* 0 type 46, 1 type 63 */
#define STATS_GATE_FLAG    320
#define WG_FLAGS           140
#define WG_TOUCHED         0x8u
#define SW_FORCED_MAX      16

typedef uint64_t (__fastcall *ObjInitFn)(void *actor, void *desc);
typedef void     (__fastcall *ObjTickFn)(void *actor);
typedef char     (__fastcall *UseAnimFn)(void);
typedef void     (__fastcall *BindFrameFn)(void *sprite, uint64_t a2, uint32_t frame, int a4);

uint32_t monsters_place_key(void);   /* monsters.c: the maze place key (0 outside the maze) */
int      mp_player_index(void);      /* mp.c */
int      mp_peer_synced(int peer);   /* mp.c: that player shares this PC world right now */
int      mp_player_room(int i);      /* mp.c: player i's room, -1 when unknown */

static int        s_swOk;
static struct { int16_t flag; uint16_t room; uint32_t place, at; } s_swLocal[WO_TOUCH_MAX];   /* real touches here */
static int        s_swLocalN;
static int16_t    s_swSent[WO_TOUCH_MAX];
static int        s_swSentN;
static uint32_t   s_swSentAt;
static WoTouchSet s_swRemote[4];     /* per player index */
static uint8_t   *s_swForced[SW_FORCED_MAX];   /* switches whose scene latch sw_tick holds (compared only) */
static int        s_swForcedN;
static uint32_t   s_swHeldLog;

static uint8_t *gate_byte(int16_t id, uint8_t *mask)
{
    uint8_t *gb = RF4V(uint8_t *, RVA_g_gameFlagsBuffer), *bits;
    uint32_t bit;
    if (!gb || !(bits = *(uint8_t **)(gb + 8))) return NULL;
    bit = *(uint32_t *)gb + (uint32_t)(int32_t)id;     /* zone-2 base + id, as the game computes it */
    if (bit >= GF_ZONE2_BITS) return NULL;
    *mask = (uint8_t)(1u << (bit & 7));
    return bits + (bit >> 3);
}

static int remote_touch(int16_t flag)
{
    uint16_t room = RF4V(uint16_t, RVA_g_currentRoomId);
    uint32_t place = monsters_place_key(), now = mp_tick();
    int p;
    for (p = 0; p < 4; p++)
        if (p != mp_player_index() && wo_touch_counts(&s_swRemote[p], room, place, now, flag)) return p + 1;
    return 0;
}

static void note_local_touch(int16_t flag)
{
    uint16_t room = RF4V(uint16_t, RVA_g_currentRoomId);
    int i;
    for (i = 0; i < s_swLocalN; i++)
        if (s_swLocal[i].flag == flag && s_swLocal[i].room == room) { s_swLocal[i].at = mp_tick(); s_swLocal[i].place = monsters_place_key(); return; }
    if (s_swLocalN >= WO_TOUCH_MAX) return;
    s_swLocal[s_swLocalN].flag = flag;
    s_swLocal[s_swLocalN].room = room;
    s_swLocal[s_swLocalN].place = monsters_place_key();
    s_swLocal[s_swLocalN].at = mp_tick();
    s_swLocalN++;
}

static int forced_index(const uint8_t *a)
{
    int i;
    for (i = 0; i < s_swForcedN; i++) if (s_swForced[i] == a) return i;
    return -1;
}

static void bind_frame(uint8_t *a, uint32_t frame)
{
    uint8_t *spr = *(uint8_t **)(a + SW_SPRITE);
    if (!spr || *(uint32_t *)spr != 2 || !*(void **)(spr + 160) || *(uint32_t *)(spr + 188) == frame) return;
    if (((UseAnimFn)RF4(RVA_Sprite_UseAnimFrame))()) ((BindFrameFn)RF4(RVA_Sprite_BindAnimationFrame))(spr, 0, frame, 0);
    else ((BindFrameFn)RF4(RVA_Sprite_BindFrameTexture))(spr, 0, frame, 0);
}

static void __fastcall sw_tick(uint8_t *a)
{
    ObjTickFn orig = (ObjTickFn)RF4(RVA_FlagSwitch_Tick);
    uint8_t *st, *w, *gb, mask = 0;
    int16_t flag;
    int hold, mode, real, remote = 0, k;
    if (!s_swOk || !mp_session_running() || (RF4V(uint32_t, RVA_g_globalGameStateFlags) & GSF_NO_PLAYER)
        || !(st = *(uint8_t **)(a + ACTOR_STATS)) || !(w = *(uint8_t **)(a + SW_WIDGET))) { orig(a); return; }
    flag = *(int16_t *)(st + STATS_GATE_FLAG);
    hold = !a[SW_HOLD];
    mode = a[SW_MODE] != 0;
    real = (*(uint32_t *)(w + WG_FLAGS) & WG_TOUCHED) != 0;
    if (hold && real) note_local_touch(flag);
    if (hold && !real) remote = remote_touch(flag);
    k = forced_index(a);
    if (remote) {
        if ((gb = gate_byte(flag, &mask)) != NULL) {   /* what the touch handler does on the presser PC */
            if (mode) *gb &= (uint8_t)~mask; else *gb |= mask;
        }
        if (!a[SW_LATCH]) {                             /* the scene is the presser's */
            a[SW_LATCH] = 1;
            if (k < 0 && s_swForcedN < SW_FORCED_MAX) s_swForced[s_swForcedN++] = a;
        }
        *(uint32_t *)(w + WG_FLAGS) |= WG_TOUCHED;
        orig(a);
        *(uint32_t *)(w + WG_FLAGS) &= ~WG_TOUCHED;      /* only for this call; HitTask_Tick owns the bit */
        if (s_swHeldLog != (uint32_t)(flag + 1) * 8u + (uint32_t)remote) {
            s_swHeldLog = (uint32_t)(flag + 1) * 8u + (uint32_t)remote;
            mp_log("world: switch of flag %d held down by player %d here", flag, remote);
        }
    } else {
        if (k >= 0 && !real) {                          /* released: the latch the game would have reset */
            a[SW_LATCH] = 0;
            s_swForced[k] = s_swForced[--s_swForcedN];
        }
        orig(a);
    }
    if ((gb = gate_byte(flag, &mask)) != NULL) {
        int set = (*gb & mask) != 0;
        if (!hold && !mode && set) a[SW_LATCH] = 1;     /* stays down, pressed: as the init sets it */
        bind_frame(a, (uint32_t)wo_switch_frame(hold, mode, real || remote, set));
    }
}

static void sw_adopt(uint8_t *a)
{
    uint8_t *t = a ? *(uint8_t **)a : NULL;
    if (t && *(void **)(t + TASK_TICK) == RF4(RVA_FlagSwitch_Tick)) *(void **)(t + TASK_TICK) = (void *)sw_tick;
}

static uint64_t __fastcall init_switch46(void *a, void *d)
{
    uint64_t r = ((ObjInitFn)RF4(RVA_Init_FlagSwitch))(a, d);
    __try { sw_adopt((uint8_t *)a); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return r;
}

static uint64_t __fastcall init_switch63(void *a, void *d)
{
    uint64_t r = ((ObjInitFn)RF4(RVA_Init_ToggleSwitch))(a, d);
    __try { sw_adopt((uint8_t *)a); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return r;
}

/* ---- hazards (2026-10-30)
 *
 * Map-object hazards ran on each PC with its own random rolls and timers, so the players saw different
 * rocks and eruptions. Shipped maps use: falling rocks (MOBJ 31, MapObj_TickFallingRockHazard +0x149550:
 * countdown, then a random walkable spot within the radius, Effect_ApplyByKindAndSpawn kind 94 / 95 at the
 * E8 +0x1496EF with the actor moved there for the call; K51..), eruptions (54 / 55, MapObj_InitEruptionHazard
 * +0x150B60 rolls the first delay 0..127, MapObj_TickEruptionHazard +0x150DE0 fires kind 0x44 every period;
 * E84, H..), and the proximity trap (59, Actor_TickProximityTriggeredEffect +0x150AF0: a 48-frame burst of
 * kind 0x122 once this PC's player is within 0x40000 in x; C17). Storms (29) push every actor the same way
 * (their roll only places particles) and wind zones (30) push whoever stands in them: left as they are.
 * In a session the place's monster authority runs the rocks and eruptions and sends each firing (WO_HAZARD:
 * type, spawn spot, the spot it fired at, the effect kind); the others do not tick them and fire the same
 * effect at the same spot on their copy, so the same rock falls everywhere and each PC's own player takes
 * its hit. The trap also starts for another player's character near it. */
#define RVA_Init_FallingRock     0x1494A0
#define RVA_Tick_FallingRock     0x149550
#define RVA_RockEffectSite       0x1496EF   /* E8 Effect_ApplyByKindAndSpawn in MapObj_TickFallingRockHazard */
#define RVA_Init_Eruption        0x150B60
#define RVA_Tick_Eruption        0x150DE0
#define RVA_Init_ProxTrap        0x1508F0
#define RVA_Tick_ProxTrap        0x150AF0
#define RVA_Effect_ApplyByKind   0xECEC0    /* Effect_ApplyByKindAndSpawn(task, kind, level) */
#define HZ_MAX       48
#define HZ_TIMER     576                    /* eruption: u32 frame count, reset to 0 when it fires */
#define HZ_TRAP_RUN  576                    /* trap: u32 burst counter (0 = waiting) */
#define HZ_TRAP_REACH 0x40000
typedef uint64_t (__fastcall *EffectFn)(void *task, uint32_t kind, int level);
typedef void (__fastcall *TickFn)(void *actor);
extern void *puppet_actor(int peer);   /* puppet.c: live body of peer 1..3 */
int monsters_place_role(int *stream_from);   /* monsters.c: 0 off, 1 authority, 2 mirror */
static struct { uint8_t *a; int16_t type, sx, sy; uint16_t room; uint32_t place; } s_haz[HZ_MAX];
static int s_hazOk, s_hazRockSite;
static uint32_t s_hazSent, s_hazRx, s_hazLogAt;

static int hz_shared(void) { return s_hazOk && mp_session_running() && mp_world_ready(); }
static int hz_authority(void) { return monsters_place_role(NULL) == 1; }

static void hz_register(uint8_t *a, int type)
{
    uint16_t room = RF4V(uint16_t, RVA_g_currentRoomId);
    uint32_t place = monsters_place_key();
    int i, freeI = -1;
    for (i = 0; i < HZ_MAX; i++) {
        if (s_haz[i].a && (s_haz[i].room != room || s_haz[i].place != place)) s_haz[i].a = NULL;   /* another map's: gone */
        if (s_haz[i].a == a) freeI = i;
        if (freeI < 0 && !s_haz[i].a) freeI = i;
    }
    if (freeI < 0) return;
    s_haz[freeI].a = a; s_haz[freeI].type = (int16_t)type;
    s_haz[freeI].sx = (int16_t)(*(int32_t *)(a + 0x58) >> 12); s_haz[freeI].sy = (int16_t)(*(int32_t *)(a + 0x5C) >> 12);
    s_haz[freeI].room = room; s_haz[freeI].place = place;
}

static int hz_find_a(const uint8_t *a)
{
    int i;
    for (i = 0; i < HZ_MAX; i++) if (s_haz[i].a == a) return i;
    return -1;
}

static void hz_send(int i, int32_t x, int32_t y, uint32_t kind)
{
    MsgWorldObj m;
    int p;
    memset(&m, 0, sizeof m);
    m.type = M_WOBJ; m.kind = WO_HAZARD; m.from = (uint8_t)mp_player_index(); m.n = 8;
    m.room = s_haz[i].room; m.ver = WO_VER; m.place = s_haz[i].place;
    m.ids[0] = s_haz[i].type; m.ids[1] = s_haz[i].sx; m.ids[2] = s_haz[i].sy;
    memcpy(&m.ids[3], &x, 4); memcpy(&m.ids[5], &y, 4);
    m.ids[7] = (int16_t)kind;
    if (mp_is_host()) { for (p = 1; p < 4; p++) if (mp_peer_synced(p)) mp_world_send(p, &m, sizeof m); }
    else if (mp_peer_synced(0)) mp_world_send(0, &m, sizeof m);
    s_hazSent++;
}

/* falling rock: the authority's drop goes out with its spot (the actor stands there for the call) */
static uint64_t __fastcall rock_effect_hook(void *task, uint32_t kind, int level)
{
    __try {
        uint8_t *a = task ? *(uint8_t **)((uint8_t *)task + TASK_WORK_BUFFER) : NULL;
        int i = a ? hz_find_a(a) : -1;
        if (i >= 0 && hz_shared() && hz_authority()) hz_send(i, *(int32_t *)(a + 0x58), *(int32_t *)(a + 0x5C), kind);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return ((EffectFn)RF4(RVA_Effect_ApplyByKind))(task, kind, level);
}

static void __fastcall rock_tick(void *actor)
{
    if (hz_shared() && !hz_authority()) return;   /* the authority's drops arrive instead */
    ((TickFn)RF4(RVA_Tick_FallingRock))(actor);
}

static void __fastcall eruption_tick(void *actor)
{
    uint8_t *a = (uint8_t *)actor;
    uint32_t before;
    if (hz_shared() && !hz_authority()) return;
    before = *(uint32_t *)(a + HZ_TIMER);
    ((TickFn)RF4(RVA_Tick_Eruption))(actor);
    __try {
        int i;
        if (hz_shared() && before && *(uint32_t *)(a + HZ_TIMER) == 0 && (i = hz_find_a(a)) >= 0)   /* it fired */
            hz_send(i, *(int32_t *)(a + 0x58), *(int32_t *)(a + 0x5C), 0x44);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static void __fastcall trap_tick(void *actor)
{
    uint8_t *a = (uint8_t *)actor;
    __try {
        if (hz_shared() && *(uint32_t *)(a + HZ_TRAP_RUN) == 0) {
            int p;
            for (p = 1; p <= 3; p++) {
                uint8_t *pp = (uint8_t *)puppet_actor(p);
                int32_t dx;
                if (!pp) continue;
                dx = *(int32_t *)(pp + 0x58) - *(int32_t *)(a + 0x58);
                if (dx < 0) dx = -dx;
                if (dx < HZ_TRAP_REACH) { *(uint32_t *)(a + HZ_TRAP_RUN) = 1; break; }   /* another player walked in */
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    ((TickFn)RF4(RVA_Tick_ProxTrap))(actor);
}

static void hz_adopt(uint8_t *a, int type, uint32_t origTick, void *ours)
{
    uint8_t *t = a ? *(uint8_t **)a : NULL;
    if (!t || *(void **)(t + TASK_TICK) != RF4(origTick)) return;
    *(void **)(t + TASK_TICK) = ours;
    hz_register(a, type);
}
static uint64_t __fastcall init_rock(void *a, void *d)
{
    uint64_t r = ((ObjInitFn)RF4(RVA_Init_FallingRock))(a, d);
    __try { hz_adopt((uint8_t *)a, 31, RVA_Tick_FallingRock, (void *)rock_tick); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return r;
}
static uint64_t __fastcall init_eruption(void *a, void *d)
{
    uint64_t r = ((ObjInitFn)RF4(RVA_Init_Eruption))(a, d);
    __try { hz_adopt((uint8_t *)a, 55, RVA_Tick_Eruption, (void *)eruption_tick); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return r;
}
static uint64_t __fastcall init_trap(void *a, void *d)
{
    uint64_t r = ((ObjInitFn)RF4(RVA_Init_ProxTrap))(a, d);
    __try { hz_adopt((uint8_t *)a, 59, RVA_Tick_ProxTrap, (void *)trap_tick); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return r;
}

/* another PC's hazard fired: the same effect at the same spot on this PC's copy (matched by type and spawn spot) */
static void on_hazard(int peer, const MsgWorldObj *m)
{
    int from = mp_is_host() ? peer : m->from, i, p;
    int32_t x, y;
    if (from < 0 || from >= 4 || from == mp_player_index() || m->ver != WO_VER || m->n < 8) return;
    if (!mp_is_host() && peer != 0) return;
    if (mp_is_host()) {                                             /* relay to the other guests */
        MsgWorldObj r = *m;
        r.from = (uint8_t)from;
        for (p = 1; p < 4; p++) if (p != from && mp_peer_synced(p)) mp_world_send(p, &r, sizeof r);
    }
    if (!hz_shared() || m->room != RF4V(uint16_t, RVA_g_currentRoomId) || m->place != monsters_place_key()) return;
    if ((uint16_t)m->ids[7] != 94 && (uint16_t)m->ids[7] != 95 && (uint16_t)m->ids[7] != 0x44) return;   /* secgame: only these kinds */
    memcpy(&x, &m->ids[3], 4); memcpy(&y, &m->ids[5], 4);
    for (i = 0; i < HZ_MAX; i++) {
        uint8_t *a = s_haz[i].a, *t;
        int32_t ox, oy;
        if (!a || s_haz[i].type != (m->ids[0] == 54 ? 55 : m->ids[0]) || s_haz[i].sx != m->ids[1] || s_haz[i].sy != m->ids[2]
            || s_haz[i].room != m->room || s_haz[i].place != m->place) continue;
        __try {
            if (!(t = *(uint8_t **)a)) return;
            ox = *(int32_t *)(a + 0x58); oy = *(int32_t *)(a + 0x5C);
            *(int32_t *)(a + 0x58) = x; *(int32_t *)(a + 0x5C) = y;
            ((EffectFn)RF4(RVA_Effect_ApplyByKind))(t, (uint16_t)m->ids[7], 0);
            *(int32_t *)(a + 0x58) = ox; *(int32_t *)(a + 0x5C) = oy;
            s_hazRx++;
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        break;
    }
    if (mp_tick() - s_hazLogAt >= 1800 && (s_hazSent || s_hazRx)) {
        mp_log("world: hazards in the last 30 s: %u firings sent, %u received and played here", s_hazSent, s_hazRx);
        s_hazSent = s_hazRx = 0; s_hazLogAt = mp_tick();
    }
}

static void hz_install(void)
{
    static const struct { int type; uint32_t init; void *ours; const char *what; } k[] = {
        { 31, RVA_Init_FallingRock, (void *)init_rock,     "map object init 31 (falling rocks)" },
        { 54, RVA_Init_Eruption,    (void *)init_eruption, "map object init 54 (eruption)" },
        { 55, RVA_Init_Eruption,    (void *)init_eruption, "map object init 55 (eruption)" },
        { 59, RVA_Init_ProxTrap,    (void *)init_trap,     "map object init 59 (proximity trap)" },
    };
    int i, n = 0;
    s_hazRockSite = hook_call(RVA_RockEffectSite, RVA_Effect_ApplyByKind, (void *)rock_effect_hook);
    for (i = 0; i < (int)(sizeof k / sizeof k[0]); i++) {
        uint64_t e = (uint64_t)RF4(k[i].init), w = (uint64_t)k[i].ours;
        n += patch_bytes(RVA_g_mapObjTypeInitTable + 8u * (uint32_t)k[i].type, (const uint8_t *)&e, (const uint8_t *)&w, 8, k[i].what);
    }
    s_hazOk = s_hazRockSite && n == 4;
    if (!s_hazOk) mp_log("world: hazards not shared (rock site %d, %d/4 init slots)", s_hazRockSite, n);
}

static void send_touches(const int16_t *ids, int n, uint16_t room, uint32_t place)
{
    MsgWorldObj m;
    int i;
    memset(&m, 0, sizeof m);
    m.type = M_WOBJ; m.kind = WO_TOUCH; m.from = (uint8_t)mp_player_index(); m.n = (uint8_t)n;
    m.room = room; m.ver = WO_VER; m.place = place;
    memcpy(m.ids, ids, sizeof(int16_t) * (size_t)n);
    if (mp_is_host()) { for (i = 1; i < 4; i++) if (mp_peer_synced(i)) mp_world_send(i, &m, sizeof m); }
    else if (mp_peer_synced(0)) mp_world_send(0, &m, sizeof m);
}

/* Once per frame: the hold-down switches this player stood on in the last game tick go out when the
 * set changes (an empty set too) and every 30 frames while it is not empty. */
static void tick_switches(void)
{
    uint16_t room = RF4V(uint16_t, RVA_g_currentRoomId);
    uint32_t place, now = mp_tick();
    static uint16_t lastRoom = 0xFFFF;
    int16_t ids[WO_TOUCH_MAX];
    int n = 0, i, j;
    if (!s_swOk) return;
    if (!mp_session_running() || !mp_world_ready()) {
        s_swLocalN = s_swSentN = s_swForcedN = 0;
        memset(s_swRemote, 0, sizeof s_swRemote);
        return;
    }
    if (room != lastRoom) { s_swForcedN = 0; lastRoom = room; }   /* the switches of the old room are gone */
    place = monsters_place_key();
    for (i = j = 0; i < s_swLocalN; i++) {
        if (now - s_swLocal[i].at > 2) continue;                   /* not touched in the last game tick */
        s_swLocal[j++] = s_swLocal[i];
        if (s_swLocal[i].room == room && s_swLocal[i].place == place) wo_add(ids, &n, s_swLocal[i].flag);
    }
    s_swLocalN = j;
    if (wo_set_equal(ids, n, s_swSent, s_swSentN) && (!n || now - s_swSentAt < 30)) return;
    send_touches(ids, n, room, place);
    memcpy(s_swSent, ids, sizeof ids);
    s_swSentN = n;
    s_swSentAt = now;
}

static void on_touch(int peer, const MsgWorldObj *m)
{
    int from = mp_is_host() ? peer : m->from, i;
    WoTouchSet *s;
    if (from < 0 || from >= 4 || from == mp_player_index() || m->ver != WO_VER || m->n > WO_IDS) return;
    if (!mp_is_host() && peer != 0) return;
    s = &s_swRemote[from];
    s->room = m->room; s->place = m->place; s->rx = mp_tick(); s->n = m->n;
    memcpy(s->ids, m->ids, sizeof(int16_t) * m->n);
    if (mp_is_host()) {                                             /* relay to the other guests */
        MsgWorldObj r = *m;
        r.from = (uint8_t)from;
        for (i = 1; i < 4; i++) if (i != from && mp_peer_synced(i)) mp_world_send(i, &r, sizeof r);
    }
}

static void sw_forget(int peer) { if (peer >= 0 && peer < 4) memset(&s_swRemote[peer], 0, sizeof s_swRemote[peer]); }

/* ---- two colour switches, one check: Water Ruins B17 (room 300)
 *
 * MOBJ type 45 (Actor_InitFlagGatedRes15289Object +0x14C6B0, char 1045) is a crystal pillar. Interacting
 * with it (Player_TickFieldInteraction +0x166770, its char-1045 branch) sets its flag (f13) and,
 * with f10 (+577) set, queues game event 27 with key 1024 + f10 (g_gameEventQueue +0xE3CCB0, {u32 27, u16 0,
 * u16 key}); NpcAi_TickEventMovementOrFinalize (+0x1F3070) starts the map bank's type 2 scene of that key.
 * A stay-down crystal (f9 = 1, +576) whose flag is set does nothing when touched again. In B17 both crystals
 * (flags 154, 155, f10 = 1) run scene 1025 (tail bank 300 pc 0x0C02), which only proceeds when both flags
 * are set: the quake, flags 86 = 0 / 87 = 1 (the way on) and AdvanceStoryProgress(82). Two players pressing
 * one each less than a sync delay apart both found the other flag clear, and neither crystal fires again.
 * Of all 872 maps' type 45 records with f10 (B17, E30, E53, E91, M37, M39, M40, M43, M44, M59), only B17's
 * scene checks more than its own flag; floor switches with f10 (D10, D20, E27, E28, J26) check none.
 * So, in a session: when both flags are set and the scene's result flag 87 is still clear for 5 s (a
 * scene that succeeded sets 87 about 1.5 s after the press), the lowest-numbered player in the room queues
 * the same game event the crystal queues (at most 3 times per visit). Op 651 AdvanceStoryProgress is a
 * maximum (Script_VMOp_AdvanceStoryProgressMax +0x21DB10), so a second run would change nothing lasting. */
#define RVA_g_gameEventQueue      0xE3CCB0   /* 32 x 8 B game events, kind u16 at +0 (0 = free) */
#define GE_RUN_MAP_SCENE_BY_KEY   27         /* {u32 27, u16 0, u16 key}: the map bank's type 2 scene of key */
#define LP_WAIT                   300        /* frames both flags must stay set without the result */
#define LP_TRIES                  3
static const struct { uint16_t room; int16_t a, b, done; uint16_t key; } k_leverPairs[] = {
    { 300, 154, 155, 87, 1025 },   /* MAP_DUNG_B17: crystals 154 / 155, result 87, scene 1025 */
};
static struct { uint16_t room; uint32_t since; int tries; } s_lp;

static int zone2_flag(int16_t id)
{
    uint8_t mask = 0, *b = gate_byte(id, &mask);
    return b ? (*b & mask) != 0 : -1;
}

static int lowest_in_room(uint16_t room)
{
    int i, me = mp_player_index();
    for (i = 0; i < me; i++) if (mp_player_room(i) == (int)room) return 0;
    return 1;
}

static int queue_game_event(uint64_t ev)
{
    uint64_t *q = (uint64_t *)RF4(RVA_g_gameEventQueue);
    int i;
    for (i = 0; i < 32; i++) if (!(uint16_t)q[i]) { q[i] = ev; return 1; }
    return 0;
}

static void tick_lever_pairs(void)
{
    uint16_t room = RF4V(uint16_t, RVA_g_currentRoomId);
    int i;
    if (room != s_lp.room) { memset(&s_lp, 0, sizeof s_lp); s_lp.room = room; }
    if (!mp_session_running()) { s_lp.since = 0; return; }
    for (i = 0; i < (int)(sizeof k_leverPairs / sizeof k_leverPairs[0]) && k_leverPairs[i].room != room; i++) {}
    if (i == (int)(sizeof k_leverPairs / sizeof k_leverPairs[0])) return;
    if (zone2_flag(k_leverPairs[i].a) != 1 || zone2_flag(k_leverPairs[i].b) != 1 || zone2_flag(k_leverPairs[i].done) != 0) {
        s_lp.since = 0;
        return;
    }
    if (!s_lp.since) { s_lp.since = mp_tick() | 1; return; }
    if (mp_tick() - s_lp.since < LP_WAIT || s_lp.tries >= LP_TRIES) return;
    if (!lowest_in_room(room) || mp_local_scene(1) || *(uint16_t *)RF4(RVA_g_gameEventQueue)) return;
    if (!queue_game_event(GE_RUN_MAP_SCENE_BY_KEY | (uint64_t)k_leverPairs[i].key << 48)) return;
    s_lp.tries++;
    s_lp.since = mp_tick() | 1;
    mp_log("world: room %u: switches %d and %d are both on but their scene never ran; scene %u queued here (try %d)",
           room, k_leverPairs[i].a, k_leverPairs[i].b, k_leverPairs[i].key, s_lp.tries);
}

/* ------------------------------------------------------------------ frame / lifecycle */

void world_tick(void)
{
    if (!s_installed) return;
    tick_day();
    tick_event_bit();
    tick_story_cache();
    tick_records();
    tick_pools_host();
    tick_pools_guest();
    tick_switches();
    if (!map_settled()) return;      /* map objects wait until the map is in place */
    tick_lever_pairs();
    tick_furniture();
    tick_forage_respawn();
    tick_objects();
    tick_crops();
}

void world_reset(void)
{
    memset(s_cropDirty, 0, sizeof s_cropDirty);
    memset(s_objDirty, 0, sizeof s_objDirty);
    memset(s_regDirty, 0, sizeof s_regDirty);
    memset(s_npcDirty, 0, sizeof s_npcDirty);
    memset(s_monDirty, 0, sizeof s_monDirty);
    s_cropPending = s_objPending = s_regPending = s_recPending = 0;
    s_forageRespawn = 0;
    s_hostDayPending = 0;
    s_dayPending = 0;   /* a world load builds the schedules itself; left set, tick_day refreshed them at the title */
    s_eventBad = 0;
    memset(s_resv, 0, sizeof s_resv);
    memset(s_pool, 0, sizeof s_pool);
    s_swLocalN = s_swSentN = s_swForcedN = 0;
    memset(s_swRemote, 0, sizeof s_swRemote);
}

void world_install(void)
{
    int ok = 0;
    s_rgCrop = ss_region_index("crop_tiles");
    s_rgObj = ss_region_index("field_objects");
    s_rgReg = ss_region_index("entity_registry");
    s_rgNpcRec = ss_region_index("npc_bonus");
    s_rgMonRec = ss_region_index("monster_bonus");
    s_furnOk = !memcmp(RF4(RVA_str_furniture), "furniture", 10);
    if (!s_furnOk) mp_log("world: furniture task name not found; furniture refresh off");
    ok += hook_call(RVA_DaySite_TimeAdvance, RVA_Day_OnAdvance, (void *)day_hook_play);
    ok += hook_call(RVA_DaySite_Sleep1, RVA_Day_OnAdvance, (void *)day_hook_sleep);
    ok += hook_call(RVA_DaySite_Sleep2, RVA_Day_OnAdvance, (void *)day_hook_sleep);
    ok += patch_cal_call(RVA_CalCall_6am, "6:00 calendar callbacks");
    ok += patch_cal_call(RVA_CalCall_Hourly, "hourly calendar callbacks");
    ok += hook_call(RVA_TillSite_ForceSpawn, RVA_Map_ForceSpawnAtFirstFreeSlot, (void *)till_spawn_hook);
    ok += hook_call(RVA_DailySite_ForceSpawn, RVA_Map_ForceSpawnAtFirstFreeSlot, (void *)daily_spawn_hook);
    ok += hook_call(RVA_GiveSite_Script, RVA_TileObject_AddToActiveTable, (void *)give_tile_object_hook);
    ok += hook_call(RVA_GiveSite_Wedding, RVA_TileObject_AddToActiveTable, (void *)give_tile_object_hook);
    ok += hook_call(RVA_ObjSite_SpawnAll, RVA_Map_HandleSpecialTrigger, (void *)obj_spawn_hook);
    ok += hook_call(RVA_ObjSite_Sprite, RVA_Map_HandleSpecialTrigger, (void *)obj_spawn_hook);
    ok += hook_call(RVA_ObjSite_Script, RVA_Map_HandleSpecialTrigger, (void *)obj_spawn_hook);
    ok += hook_call(RVA_MonsterSweep_ToolHitSite, RVA_TileObject_ApplyToolHit, (void *)monster_toolhit_hook);
    ok += hook_call(RVA_WeatherSite_TimeAndWind, RVA_Weather_TickFieldEffects, (void *)weather_field_hook);
    ok += hook_call(RVA_WeatherSite_TaskTick, RVA_Weather_TickFieldEffects, (void *)weather_field_hook);
    {   /* 5: the two flag-switch init slots (chests.c wraps 44 and 53 the same way) */
        static const uint8_t tickHead[] = { 0x48, 0x83, 0xEC, 0x28, 0x48, 0x83, 0xB9, 0x30, 0x01, 0x00, 0x00, 0x00 };
        uint64_t e46 = (uint64_t)RF4(RVA_Init_FlagSwitch), w46 = (uint64_t)init_switch46;
        uint64_t e63 = (uint64_t)RF4(RVA_Init_ToggleSwitch), w63 = (uint64_t)init_switch63;
        s_swOk = !memcmp(RF4(RVA_FlagSwitch_Tick), tickHead, sizeof tickHead)
              && patch_bytes(RVA_g_mapObjTypeInitTable + 8 * 46, (const uint8_t *)&e46, (const uint8_t *)&w46, 8, "map object init 46 (floor switch)");
        if (s_swOk && !patch_bytes(RVA_g_mapObjTypeInitTable + 8 * 63, (const uint8_t *)&e63, (const uint8_t *)&w63, 8, "map object init 63 (switch zone)"))
            mp_log("world: switch zone init not wrapped; type-63 zones are not shared");
        if (!s_swOk) mp_log("world: floor switch tick or init slot has unexpected bytes; hold-down switches are per PC");
        ok += s_swOk;
    }
    hz_install();   /* hazards: falling rocks, eruptions, the proximity trap */
    s_installed = 1;
    mp_log("world: %d/16 hooks; regions crop %d objects %d furniture %d npc %d monster %d",
           ok, s_rgCrop, s_rgObj, s_rgReg, s_rgNpcRec, s_rgMonRec);
}
