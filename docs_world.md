# Live world refresh (`src/world.c`)

> **Purpose.** What the game caches in live objects on the current map, and how world.c makes those objects follow the shared bytes that the state sync writes; plus the day-change rule, the guest's field-work gate and the town-event bit repair.
> **Verified** 2026-10-20 against the RF4S.exe IDB (read-only): every function, call site and offset below was decompiled or disassembled there; the expected bytes of every patched site were read from the image. All addresses are `RF4S.exe+RVA`.
> **Status.** world.c compiles clean (`cl /W4 /WX /c`). Nothing has run in the game yet. The edits that mp.c, state_regions.h and build.bat need are in §7.

## 1. Map objects on the current map

The write hook (`world_write_hook`) is only called for regions that carry `SSF_CUSTOM`. It runs before the engine's memcpy, so it sees the old and the new bytes. It records which elements changed and returns 0, so the engine still does the write. `world_tick` then does, per changed element, what the game's own code does after it changes the same bytes.

### 1a. Crop and debris tiles (`crop_tiles`)

The farm task work `g_currentMapTiles` (+0xE95D50) holds 9 fields × 76 tiles × 64 B (+72). Bytes +0..+11 are synced. The rest is runtime state:

| Tile offset | Runtime field | Written by |
|---|---|---|
| +24 | soil record pointer | `Crop_FinalizeTickResolve` (+0x190C00) via `TileObject_FindAt` |
| +32 | sprite (MCSprite, lazily created) | `MapEntity_RecomputeTileLink` (+0x190190) |
| +40 | sprite archive id | RecomputeTileLink, `Crop_FinalizeWriteState` (+0x1908C0) |
| +42/+44/+45/+46 | tile flags, body radius, growth stage, water/soil overlay bits | `Crop_FinalizeTickResolve` |
| +47 | field index | the loader, `Map_PopulateEntitySlot` |
| +56 | hit link (radius and place fixed at creation) | RecomputeTileLink |

The game's own sequences, read in the IDB:

- **Plant / water** (`TileObject_ApplyToolHit` +0x18A7D0, cases 2/3): they change the tile, then call `Tile_SetWateredOrTilledRenderVariant` and `Crop_FinalizeWriteState`. FinalizeWriteState re-resolves the archive (`MapEntity_ResolveSpriteArchiveId`) and rebinds the sprite when it changed. It also sets the wither tint and the size scale.
- **Destroy / harvest**: `FarmTile_DestroyAndClear` (+0x190BD0) = `FarmTile_QueueSpriteForDeferredRelease` + clear kind + `dword +42 = 0x40000000`.
- **Spawn / till** (`Map_PopulateEntitySlot` +0x1876F0): `Crop_FinalizeTickResolve`, then `MapEntity_RecomputeTileLink` when the field is on display, then the sprite fade-in bits (`sprite +964 = (x & 0xFFE1FFFF) | 0x10000`).
- **Display**: `Scene_RebuildFarmTileDisplay` (+0x187FC0) sets `+4` = displayed field index (−1 for none), `+6` bit 0, `+48` = that field's tiles. It releases the old field's sprites and calls RecomputeTileLink for each live tile. `FarmFieldTask_UpdateHudAndObjectSprites` (+0x18F740) repositions every sprite from the packed place each frame and registers the hit links. The soil overlays (archives 1804/1805) are instanced from the +46 bits by `FarmTile_RenderCrop200/201Instances`.

**world.c, per changed tile** (any field, up to 24 per frame):

1. kind 0 → `FarmTile_DestroyAndClear`;
2. else set +47 = field. If the kind or the place changed and the field is on display, release the sprite first.
3. `Crop_FinalizeTickResolve`. This also runs for fields that are not on display, because the stage and flags in the runtime bytes would otherwise be stale when the player walks in. The harvest test reads `+45`.
4. On the displayed field: `MapEntity_RecomputeTileLink` (with the fade-in) when the sprite or hit link is missing, otherwise `Crop_FinalizeWriteState`.

Rocks, stumps, weeds, branches and ore on the farm fields are tiles of kinds 1..37, so they take the same path. `soil_records` has no visuals of its own.

**Tilling race.** `Tool_TillGroundAndSpawnSoilTile88` uses `Map_ForceSpawnAtFirstFreeSlot` (+0x1878A0), which takes the first free tile. Two players tilling in the same window would fill the same tile with different places, and host_wins would keep one. The call at +0x189FEB is hooked: a guest in a session fills from the last free tile instead, with the same ATTR 0x20 gate. Two guests can still collide with each other.

### 1b. Objects on non-field maps (`field_objects`)

`*(g_currentMapTiles +216)` = 512 u16 records: bit 0 = used, bits 1..10 = room, bits 11..15 = hits left. A record with bit 0 set and a value below 0x800 means "destroyed today". `Map_HandleSpecialTriggerEntity` (+0x187A00) spawns the map's objects on load as dynamic tiles at `+224` (count `+9`, ≤ 32), with tile `+16` → its record. It allocates the record by (room, nth object); otherwise it takes the first free one. A hit writes `(tile+8 & 31) << 11` into the record, and HP 0 destroys the tile (`FarmTile_DestroyAndClear`). The night memsets the block (`Crop_AdvanceAllTilesForSleep`).

**world.c**: for a changed record that a live dynamic tile points at:

- destroyed → `FarmTile_DestroyAndClear`;
- fewer hits → lower `tile+8`;
- a record whose room no longer matches → detach the tile (`+16 = NULL`, logged).

**Allocation race:** two PCs entering different maps can claim the same free record. host_wins then gives one map's objects the other map's record. The detach stops the corruption, but that object's state is no longer shared. A clean fix needs per-room allocation (not done).

### 1c. Placed furniture (`entity_registry`)

`g_mapEntityRegistry_64slots` (+0xE95D60): `dword0 = item<<16 | 0x8000 (active) | room`, `dword1 = y<<16 | x`. The furniture visual is an actor task named `"furniture"` (string +0x4E5528), a direct child of `g_gameMainTask`, spawned by `TileObject_SpawnFurnitureVisualTask(slot, item, x, y)` (+0x191670). Actor fields: +560 slot, +8 = item+2048, +88/+92 Q12 place. Its tick (IDB name `Fishing_TickBobberPhysicsAndDespawnOnRegistrySignal`, +0x191A60) rewrites the record's room/x/y from the actor **every frame**. It despawns itself (dirt clouds + `Task_MarkForDestruction`) when the record loses 0x8000. Visuals are built on room entry by `TileObject_RespawnActiveVisualsForContext` (+0x190D70, from `Scene_FinalizeMajorTransition`), which skips the player's carried object.

**world.c**, per changed slot, while the map is settled (no `GSF_ARRIVING`/`GSF_FADE`):

- skip the slot the local player carries;
- remove extra visuals of the slot;
- remove the visual if the record is inactive, in another room, or a different item;
- spawn a visual (+ dirt clouds, like `TileObject_AddToActiveTableAtTile`) for an active record in this room that has none;
- move the actor when x/y differ.

Removal = `Effect_SpawnSixRandomScatteredDirtCloudsAroundActor` + `Task_MarkForDestruction`. A marked task stops running the furniture tick, so it stops writing the record.

### 1d. Field work by monsters and weather (guest gate)

- **Barn monsters.** The farm-work roster ticks `FarmMonster_TickFarmWorkStateMachine` (+0x17F8F0), per frame from `MonsterRoster_TickActiveMonsterSlotProcessor` and as a whole day from the 6:00 callback `Calendar_OnDayBoundary_RefreshMonsterFarm`. States 3..6 call `FarmMonster_TickFieldSweepToolUse` (+0x180090). It reads the shipping bin only to find a free slot. **Every** change goes through its single `TileObject_ApplyToolHit` call at +0x1807EB: clear (tools 7/8/9), plant (2, with the seed price paid only when the call returns nonzero), water (3), harvest (5). In the harvest, the non-player branch of `Tile_ResolvePickupAndAwardItem_FishingAndGeneric` ships into the bin, and the axe/hammer non-player branches add lumber/stone. That call is hooked: on a guest in a session it returns 0. The monster still walks to each tile, plays its tool animation and moves its cursor on, but no tile, bin or gold changes.
- **Villagers / companions.** The only other `ApplyToolHit` callers are the player's (`Player_DispatchToolOrAttack`, `Player_TickChargedToolAreaTask`) and the weather's. The only other `Tile_ResolvePickup…` caller is `Player_TickFieldInteraction` (the player). No villager field-work path exists beyond the roster, so the player's own hits are untouched.
- **Weather.** `Weather_TickFieldEffects_RainWaterStormDebris` (+0x19E780) waters random tiles in rain, scatters storm debris (`Map_SpawnDailyRandomEntities`) and erodes ore, all on the gameplay RNG. Both call sites (+0x19D9C5, +0x19E015) are hooked: a guest in a session skips it.

The gate uses `!mp_is_host() && mp_session_running()` from patch.h. The `world_is_guest_in_session()` callback you offered is therefore not needed.

## 2. Loaded villagers and monsters (§6.6)

- **Friendship points** (villager record +12) and **monster love** (`g_MonsterFarmTable` +24, written in place by `MonsterFarm_HandlePetInteractionAndRollStatBump` through `MonsterFarm_ResolveRecordFromActor`) are not cached in actors. They are harmless.
- **The 100-byte bonus records are cached.** `Equipment_ApplyBonuses` (+0xAE150) copies `npc_bonus[id]` / `monster_bonus[actor+486]` into `stats+416` at spawn. `Save_SerializePlayerEquipment` (+0xAE750) copies it back on despawn: it is called by `Task_MarkForDestruction`, and also on save and by `Sleep_RestPlayerAndVillagers`. Before copying it sets `+416 = stats+0` (HP), `+424 = stats+4 >> 12` (RP) and the status bits. So a PC that had the actor loaded before a newer record arrived overwrites it on despawn. The engine accepts that write as a normal guest change, because the host has not touched those bytes since. **This is a real clobber.**
- **world.c:** when a synced record changes and its actor is loaded here, the record is pushed into the actor:
  - `stats+416..+515` = the record;
  - `stats+0` = HP, `stats+8` = record+4, `stats+4` = RP << 12, the same plain copies ApplyBonuses makes.
  - The write-back then carries the newer record. Derived stats (attack, …) stay as they were until the actor respawns.
- **Which actor:**
  - villager `id` 1..26: `*(*(+0xE9C490) + 8·id) +64`, checked for char id, NPC flag, `+486 < 0` and the write-back gate;
  - monster `slot`: the 11 actors at `*(+0xE9ABE0) +256+8j → +0` and party actors 1..2 with `+486 == slot`.
- **Loss case:** if both PCs changed the same loaded actor, the later write wins (host_wins semantics).

## 3. Day change outside the bed handshake (§6.3)

**There is no pass-out.** Calendar_TimeAdvance, Day_OnAdvance and the time task contain no forced sleep. Staying up lets the clock pass 24:00 and then 6:00. `Sleep_RestPlayerAndVillagers` counts all-nighters in `ActorInner +1878`, which raises the cold and fatigue roll odds.

**Where daily work runs:**

| Path | What runs |
|---|---|
| `Calendar_TimeAdvance` (+0x85630, the bottom-HUD tick), call at **+0x85815** | `Day_OnAdvance` when hour ≥ 6 on a new day (it keeps its own last day/hour at HUD work +12/+13) |
| `Player_SleepInBed` → `Save_SnapshotCalendarAndFriendship`, calls at **+0x85D54 / +0x85D6C** | `Day_OnAdvance` in a bed night. It sets the HUD's day/hour, so the +0x85815 call does not fire again. |
| `Calendar_FastForwardForSleep` (+0x19BCF0, the time task's tick and the sleep/script fast-forward) | walks the hours from the previous time (work +24..) to now. Per hour: the 8 callbacks at work +0x48, loop at **+0x19BF38**. At hour 6: the 8 at work +0xC8, loop at **+0x19BF13**. |

Day_OnAdvance does the following:

- `Sleep_RestPlayerAndVillagers`;
- clears search spots;
- `MonsterFarm_DailyTick`;
- `Day_OnAdvance_EventChecks`;
- `Day_UpdateNpcDailyFlags`;
- `Day_RefreshNpcSchedules`;
- play time;
- flag range 752..969;
- `DailyRequest_PickTodayActiveNpc`;
- clears main task work +8 bit 1 (the "slept in bed" marker).

Known callbacks:

- 6:00: `Crop_AdvanceAllTilesForSleep` (crop growth, compost), `Weather_DayRollAndPick`, `Calendar_OnDayBoundary_RefreshMonsterFarm` (a whole day of farm chores).
- Hourly: `Weather_TimeAndWindTick`, **`Map_RollAndRespawnDaily`** (0..14 farm debris per call). FarmFieldTask_Spawn registers it in the hourly table; the IDB comment says 6:00, but the code says hourly. The sub-event timer is also registered here (op 536 / `Schedule_RefreshKeyNpcs`).

**Rule implemented:**

- **Guest in a session**, all three Day_OnAdvance sites: only the per-player part runs, namely `Sleep_RestPlayerAndVillagers` (all-nighter counter, cold/fatigue rolls, sleeping XP; its villager healing gives the same result on every PC) and the main-task bit-1 clear. The day is then "pending". `world_on_full_applied()` (the host's snapshot) runs `Day_RefreshNpcSchedules`, because NPC schedules and positions are local. Fallbacks: the session ends, or 30 s pass without a snapshot. The callback dispatch skips `Crop_AdvanceAllTilesForSleep`, `Calendar_OnDayBoundary_RefreshMonsterFarm` and `Map_RollAndRespawnDaily`. Weather's own roll still runs; its data is host-only anyway.
- **Host**: everything runs. A Day_OnAdvance from the play site (+0x85815) during a session schedules `mp_host_day_advanced()` 30 frames later, so the 6:00 callbacks in the other task have run. Bed nights stay with mp.c's morning.
- **The clock sync pushing a guest across 6:00**:
  - a same-day lead makes mp.c set minute 59, so the guest's own clock rolls the hour, the callbacks fire through the dispatcher, and the Day_OnAdvance hook catches it;
  - a different day is raw-copied: `FastForward` sets previous = current on its next tick, so **no hourly or 6:00 callbacks fire for the skipped hours** (`Calendar_TimeAdvance` still calls Day_OnAdvance).
  - On a guest that does not matter now. On the **host** (a guest hours ahead, e.g. after a lone story sleep) crop growth and the farm day would be skipped for that day. See §7, item 5.

## 4. Town-event bit (§6.7)

Request word `+0xE9AC50` bit 0x4 is set only by op 536 (`Script_VMOp_StartReservedSubEvent`, together with `REG_SUBEV_NOW`, game-flags bit 162, width 9) and cleared only by op 549 (`Script_VMOp_FinishCurrentSubEvent`, together with NOW = 0). The invariant is **bit 0x4 ⇔ NOW ≠ 0**.

**No owner.** A town event is world state; any player's talk or map entry advances it. If a player drops mid-scene, the flags written so far stay. That is consistent: step scenes branch on `REG_SUBEV_U8A`. "The events of a player who left" therefore cannot be cleared.

**How the bit goes wrong here.** `requests` is host_wins **per byte** while the flags are BITS. A host change to bit 0x1 (request progress) in the same window as a guest's op 549 keeps the host's whole byte, so the 0x4 clear is lost while NOW = 0 arrives, which blocks every talk starter. The reverse loses a set.

**world.c (host, after a session was seen this run):** every 30 frames, with no scene running locally (`g_currentScene` +0xE98FA8 NULL), if the invariant has failed for 3 s it sets or clears 0x4 to match NOW and logs it. The fix replicates. The stronger fix is §7, item 4.

## 5. Hooks and patches

| Site | Expected | Becomes | Purpose |
|---|---|---|---|
| +0x85815 (Calendar_TimeAdvance) | `E8` → +0x85A60 Day_OnAdvance | `day_hook_play` | guest skip / host day notice |
| +0x85D54, +0x85D6C (Save_SnapshotCalendarAndFriendship) | `E8` → +0x85A60 | `day_hook_sleep` | guest skip in nights |
| +0x19BF28 (FastForward, 6:00 loop) | `48 8B 4F 08 FF D0` (mov rcx,[rdi+8]; call rax) | `E8 thunk; 90`. The thunk: `mov rcx,[rdi+8]; mov rdx,rax; mov rax,cal_dispatch; jmp rax`. The preceding `jz +6` still lands on `add rdi,10h`. | callback gate |
| +0x19BF49 (hourly loop) | same 6 bytes | same | callback gate |
| +0x189FEB (Tool_TillGroundAndSpawnSoilTile88) | `E8` → +0x1878A0 Map_ForceSpawnAtFirstFreeSlot | `till_spawn_hook` | guest tills from the end |
| +0x1807EB (FarmMonster_TickFieldSweepToolUse) | `E8` → +0x18A7D0 TileObject_ApplyToolHit | `monster_toolhit_hook` | guest monsters do no field work |
| +0x19D9C5 (Weather_TimeAndWindTick), +0x19E015 (WeatherTask_Tick) | `E8` → +0x19E780 | `weather_field_hook` | guest weather does not work the fields |

**Functions called:**

| Function | RVA |
|---|---|
| FarmTile_DestroyAndClear | +0x190BD0 |
| FarmTile_QueueSpriteForDeferredRelease | +0x1905A0 |
| Crop_FinalizeTickResolve | +0x190C00 |
| Crop_FinalizeWriteState | +0x1908C0 |
| MapEntity_RecomputeTileLink | +0x190190 |
| TileObject_SpawnFurnitureVisualTask | +0x191670 |
| Effect_SpawnSixRandomScatteredDirtCloudsAroundActor | +0x191F30 |
| Task_MarkForDestruction | +0xA17A0 |
| Day_RefreshNpcSchedules | +0x226B40 |
| Sleep_RestPlayerAndVillagers | +0x1679F0 |
| GameFlags_ReadField | +0x1D74B0 |
| Map_PopulateEntitySlot | +0x1876F0 |
| Tile_GetAttrAt | +0x1933D0 |

Dying test: task flags 0x100 or task tick == `Actor_TickPendingDestroyCountdown` +0xA1850. Children ring: task +0x60 first, +0x70 next.

## 6. API (`src/world.h`)

```c
void world_install(void);              /* after ss_init; region lookup + the hooks above */
int  world_write_hook(void *ctx, int region, uint32_t off, void *dst, const void *src, uint32_t len);
void world_tick(void);                 /* every frame, after the messages were applied, before collecting */
void world_reset(void);                /* wherever ss_reset is called */
void world_on_full_applied(void);      /* guest, right after ss_apply_full */
void mp_host_day_advanced(void);       /* NEW in mp.c, called by world.c */
```

## 7. Edits needed outside world.c

1. **state_regions.h:** add `SSF_CUSTOM` to `crop_tiles`, `field_objects`, `entity_registry`, `npc_bonus` and `monster_bonus`. The write hook is only called for SSF_CUSTOM rows (`put_live`).
2. **mp.c:**
   - `#include "world.h"`;
   - a chained hook: `static int write_hook(...) { return clock_write_hook(...) || world_write_hook(...); }`, installed with `ss_set_write_hook(write_hook, NULL)`;
   - `world_install()` in mp_init after that;
   - `world_tick()` in `session_frame` after `pump_network()`/`apply_options()` and before the delta collect (local_frame may call it too; it is inert there);
   - `world_reset()` next to both `ss_reset()` calls;
   - in `M_FULL`, `world_on_full_applied()` after `ss_apply_full`;
   - and:
   ```c
   void mp_host_day_advanced(void)
   {
       int i;
       if (cfg.mode != MODE_HOST || s_inNight || s_morningPending || !world_ready()) return;
       ss_rebaseline();
       for (i = 1; i < MAX_PEERS; i++) if (s_peer[i].synced) send_full(i);
       mp_log("the host's new day was sent to everyone");
   }
   ```
3. **build.bat:** add `src\world.c`.
4. **Recommended:** split the request word into its own BITS row: `SSR_DIRECT("request_word", 0xE9AC50, 2, SS_BITS, 0, 0)`, with `requests` becoming `0xE9AC52, 0x532`. Then 0x4/0x1 changes merge per bit. The §4 repair stays as a safety net.
5. **Recommended:** in `clock_write_hook`, apply a different-day time with `Calendar_SetAbsoluteDateTimeAndAdvance` (+0x19C1F0, flag 0x10 keeps the previous time) instead of the raw copy, at least on the host, so every crossed hour, 6:00 included, fires its callbacks.

## 8. Uncertain, test first

1. `MapEntity_RecomputeTileLink` / `FinalizeWriteState` called from the frame hook (before the game tick) instead of inside the tile code. Watch for sprite duplicates or the release ring asserting (`NN_ASSERT` on a non-empty ring slot).
2. Whether `GSF_ARRIVING|GSF_FADE` covers the whole room transition, so a furniture spawn cannot race `TileObject_RespawnActiveVisualsForContext` (the duplicate pass would then remove the extra one).
3. `push_record`: HP above a stale max, and whether derived stats need `Actor_RecomputeAllStats`.
4. A guest skipping `Calendar_OnDayBoundary_RefreshMonsterFarm`: its end resets each roster entry's timer (+56). Watch the guest's barn monsters the morning after.
5. `Day_RefreshNpcSchedules` called alone with (0, NULL), as the `0x40000` branch of Day_OnAdvance does.
6. **`monster_table` carries the farm-work AI state.** `TickFarmWorkStateMachine` writes record +22 (current room code), +32 flags (0x10/0x70/0x10000/0x20000) and the work anchor, and the guest's roster still runs and writes them. That churns host_wins and can reset the host's monster phase. Check `ss_get_stats()->conflicts`. If it is high, either stop the guest's roster (skip `MonsterRoster_TickActiveMonsterSlotProcessor` on guests) or split those bytes off as host-only.
7. `Map_RollAndRespawnDaily` really is hourly (it is registered in the +0x48 table).

## 9. Single-instance test recipe (host = the game, guest = `tests/bot_guest.c`)

The bot must be built with the same `state_regions.h` (with the §7.1 flags), join, apply the full snapshot, then send deltas as `M_DELTA` runs.

1. **Crop tiles (on the host's screen).** Stand on the farm (field 0). In the bot, pick a free tile t of block 0, at logical offset `t*12` (block 0 = field 0; field f adds `f*912`). Write a kind-88 tile:
   - byte 0 = 88;
   - +8 = HP (soil default) | x<<8 | y<<19, with x/y in sub-units at a tilled-able spot in view.

   Expected: soil appears within a frame, the log shows nothing unusual, and the player can water and plant it. Then:
   - set byte 0 to 0: it disappears;
   - change an existing crop's growth days (+4 bits 8..16) past its total: the sprite switches to the ripe art;
   - set +4 bit 29: the soil turns watered.
2. **Debris.** Set a free tile to kind 1 (rock): it appears and the hammer breaks it. Set it to 0: it vanishes.
3. **Furniture.** In the bot, slot 0 (the shipping bin, room 4):
   - add 16 to x: the bin slides;
   - clear 0x8000: dirt clouds and it is gone;
   - restore it: it reappears;
   - put it in another room's id: it vanishes here.
4. **Objects (non-field map).** Stand in a town or forest map. In the bot, find a used record with this room (bits 1..10) and set it to `used | room<<1` (hits 0): the object vanishes. A smaller hits value: the next hit breaks it sooner.
5. **Records.** Take a barn monster into the party. In the bot, write `monster_bonus[slot]` +0 (HP) to a low value: the companion's HP drops at once. Dismiss it, check the bot receives the same HP back, and confirm it is not reverted.
6. **Day (host side).** Stay up past 6:00 in a session: the log shows "the host's day changed during play", then `mp_host_day_advanced` sends a full snapshot to the bot ("night N" is unchanged).
7. **Event bit.** In the bot, set request word bit 0x4 with `REG_SUBEV_NOW = 0`: after about 3 s the host logs "town-event bit repaired", and the bot receives the clear.
8. **Host regressions.** The host's barn monsters still clear, water and harvest, the weather still waters, and tilling still works. The guest-only gates (§1d, §3, tilling from the end) need a real second game.
