# Shared-state catalogue (for DESIGN.md §10)

> **Purpose.** Every live memory source the slot save reads, classified as shared world, per-player or ephemeral, with the merge rule the state sync uses for each shared region.
> **Verified** 2026-10-20 against the RF4S.exe IDB (read-only): `rf3BackupSaveDataBuild` (+0x7D6F0) decompiled and its stores resolved to RVAs, cross-checked with `rf3BackupLoadDataApply` (+0x7F770), `Save_DeserializeInventory` (+0x7F1E0), `MonsterFarm_RestoreFromSaveData` (+0x1E2F10), `ItemDatabase_AllocateAndInit` (+0x3FBE0), `ScriptTask_FirstTimeInit` (the flag block allocation at +0x1EE440), `Game_BootMainWorld` (+0x82A70) and the calendar functions. Field meanings come from docs/35 and the save editor's `rf4s_save_layout.json`. Each address used there was re-read in the IDB before it went into the table.
> **Status.** `src/state_regions.h` holds the shared rows (59 regions, 137,133 bytes). The engine `src/state_sync.c` passes its unit test (`tests/state_sync_test.c`, /W4 /WX). It has not run in the game yet. Open items are at the end.

All addresses are `RF4S.exe+RVA`. A chain such as `*(+0xE6EED0) +0x18 → +24` means: read the pointer at +0xE6EED0, read the pointer at its +0x18, then use offset 24 of that block. "file +0xNNNN" is the field's offset in `rf4_sNN.sav`. The live save buffer `g_slotSave_checksum` (+0xE728F8) is file +0.

## How the serializer is built

`rf3BackupSaveInit(task, region)` (+0x80630) runs `rf3BackupSaveDataBuild` for regions 21..40. That function either copies live globals into the save buffer, or leaves fields alone that the game keeps **in the save buffer itself** ("persisted in place": boss counts, NPC equipment, the NPC and monster bonus blocks, item-discovered and shipped-once bits, fish records, card bits, crop quality). For in-place fields, the live address is the save-buffer address. `rf3BackupContinueJustInit` (+0x81010) restores them raw.

## 1. Shared world (replicated)

Rules: **HW** = host_wins per byte. **BITS** = per-bit three-way merge: only the bits the sender changed are applied, and the host wins a bit on conflict. It handles clears too, so it is used for every bitset, including ones the game clears. **SUM** = signed per-element delta, clamped at 0 by the host. **MAX** = element-wise unsigned max. **LEX** = whole element; the later multi-word value wins. **HO** = host-only: guests never send it, and their local drift is reverted to the host's value.

### Flags, clock, weather

| Region | Location | Size | Rule | Evidence |
|---|---|---|---|---|
| game_flags | `*(+0xE9E4B0) +16` (g_gameFlagsBuffer; header `{u32 0x1000, u32 0xA00, ptr = block+16}`) | 832 | BITS | ScriptTask_FirstTimeInit allocates the block and memsets +16 for 0x340; the serializer copies `4*((nA+nB+31)>>5)` to file +0x1E8C4. `Calendar_TimeAdvance` clears ranges at 10:00/18:00 (`PackedFlags_ClearRange24`), and REG_ fields are multi-bit, so OR is unsafe. The pointer is NULLed by `Game_OnSceneUnload_TeardownNpcAiAndSceneState`. The same block is also referenced by `g_gameFlagsBuffer_dynamicHeader` (+0xE3CB60), which is **not** cleared, so use +0xE9E4B0. |
| clock | `*(*(+0xE96008) +0xB0) +4` = minute, hour, day, season, year (u32 each) | 20 | LEX, custom write | `g_calendarTask` is a Task_t ("time_task", work 0x148 B, spawned at +0x82EBB). Its work holds `+0 sec_q12, +4 minute, +8 hour, +12 day 1..30, +16 season 0..3, +20 year` (`Calendar_NormalizeTimeCarry` +0x19BF60). The serializer copies work+0..+23 to file +0x08. Seconds stay local, so the region changes once per game minute. |
| weather_pack | `*(+0xE96010) +0x38` | 4 | HW, HO | serializer packs +0x38 (code/roll/pct/streak bits); loader writes it back |
| weather_state | `*(+0xE96010) +0x40..+0x53` | 20 | HW, HO | +0x40 runey/accumulator, +0x44 roll, +0x48 pct, +0x4C streak, +0x50 runey countdown (loader) |
| weather_code | `*(+0xE96010) +0x70` | 8 | HW, HO | weather code copy (+0x70) and code (+0x74) |
| weather_storm / heavy | `*(+0xE96010) +0x778` (4) / `+0x781` (1) | 5 | HW, HO | storm dword / heavy-storm byte (serializer disasm at +0x7DDBA) |
| daily_seed | +0xE94F98 | 4 | HW, HO | g_calendarDailyRandomSeed → file +0x20698 |

Local weather fields that are **not** synced: +0x3C (the time accumulator, advanced every tick by `Weather_TimeAndWindTick` +0x19D920) and +0x62..+0x6F (wind, drawn from the gameplay RNG every tick).

### Wallet and storage

| Region | Location | Size | Rule | Evidence |
|---|---|---|---|---|
| wallet | +0xE94FA0 gold, +0xE94FA4 lumber, +0xE94FA8 stone, +0xE94FAC compost | 16 | SUM (u32 ×4) | serializer → file +0x4C/+0x3C/+0x40/+0x44; loader clamps gold 0..2e9 and materials 0..50000. +0xE94FB0 has no reference. |
| item containers | see the page table below | 77,700 (28 B × 2,775 slots) | HW | Save_DeserializeInventory copies exactly 28 bytes at `page + 24 + 48*k` |
| inventory_flags | +0xE94F76 | 2 | BITS | g_playerInventoryFlags_word (file +0x50); written by `Dungeon_OnAreaClear_AwardAchievement`, read by `Script_VMOp_QueryPlayerInventoryFlagBit` |

**Item pages under `*g_itemDatabase` (+0xE6EED0).** Each page pointer leads to a 24-byte `InventoryPageHeader_t`: +0 points to the slots (= header+24), and +8 holds the u16 slot count. `ItemDatabase_AllocateAndInit` sets that count to full capacity and never lowers it, so upgrade tiers are only the REG_STORAGE_*_LV flags. The 48-byte slots follow the header. Slot +0..+27 is the `Save_Item_t`, +28 is the slot flags (low word is the container tag, e.g. 256 fridge, 512 storage), and +32 points back to the page header (a heap pointer, never synced).

| Index | Offset | Container | Slots | Class | Save file |
|---|---|---|---|---|---|
| 0 | +0x00 | equipment | 11 | per-player | +0x5AA4 |
| 1 | +0x08 | backpack | 60 | per-player | +0x5BD8 |
| 2 | +0x10 | rune/spell page | 30 | per-player | +0x6268 (packed u16) |
| 3 | +0x18 | **fridge** | 990 | shared | +0x62A4 |
| 4 | +0x20 | **storage chest** (all tiers) | 990 | shared | +0xCEEC |
| 5 | +0x28 | **bookshelf** | 90 | shared | +0x18850 (packed u16; live slots are full 48-byte slots) |
| 6 | +0x30 | **weapon rack** | 120 | shared | +0x13B34 |
| 7 | +0x38 | **wardrobe / closet** | 120 | shared | +0x14854 |
| 8 | +0x40 | **farm tool box** | 150 | shared | +0x15574 |
| 9 | +0x48 | **shipping bin** | 300 | shared | +0x165DC |
| 10 | +0x50 | **shop box** | 15 | shared | +0x186AC |

There is no other item storage in the save. Furniture placement is the entity registry (below).

### Farm

| Region | Location | Size | Rule | Evidence |
|---|---|---|---|---|
| crop_tiles | `*(*(+0xE95D50) +72 + 8f) + 64t`, bytes +0..+11, f < 9, t < 76 | 8,208 | HW | g_currentMapTiles = the "ffarm" task work (`FarmFieldTask_Spawn` +0x184356, spawned once per world). The serializer saves qword +0 and dword +8 of each tile (file +0x18EA4). The loader then sets tile +47 = field index and runs `Crop_FinalizeTickResolve`. |
| soil_records | `*(*(+0xE95D50) +144 + 8f)`, 18 × 16 B | 2,592 | HW | file +0x1AEB4 |
| field_objects | `*(*(+0xE95D50) +216)` | 1,024 | HW | 8 × 128 B dynamic tile objects (file +0x1B8D4) |
| search_spots_today | `*(+0xE9C498)` (g_gameGlobalsSlotTable.entries[1]) | 220 | BITS | file +0x1BCD4 |
| crop_best_quality | +0xE90F61 (in place) | 55 | MAX u8 | read by `Item_GetDefaultQualityForSeedItem` (file +0x1E669) |

### NPCs and romance

| Region | Location | Size | Rule | Evidence |
|---|---|---|---|---|
| villager fields | `*(*(+0xE9C490) + 8·id)`, id 1..23, `NpcFriendshipEntry_t` (272 B) | 23 × 39 | HW / BITS | serializer loop at +0x7E620. Synced fields: +6 (2), +12..+19 (friendship u32, line cursor, +17, +18), +26 (2), +52 daily flags (BITS: talked, gift-today, dating, date state), +56..+58, +214 outing counter, +220..+233, +249 first-gift bits (BITS), +252 cards (BITS) |
| npc_bonus | +0xE729B0 (in place) | 2,700 | HW | 27 × 100-byte bonus records (level, HP, stats) of NPCs whose actor is not loaded. Read by `Equipment_ApplyBonuses`; written by `Save_SerializePlayerEquipment` and `Sleep_RestPlayerAndVillagers`. |
| npc_equipment | +0xE914FC (in place) | 6,804 | HW | 27 × 9 Save_Item_t; `Npc_GetEquipmentSlotPtr`, `Npc_ReapplyEquipSlots` |
| card_bits | +0xE94218 (in place) | 108 | BITS | children 24..26 written here directly; 1..23 mirror +252 on save |
| guest_roster | +0xE9E3B0 | 244 | HW | traveller/child records char 24..47 (file +0x1DF34) |
| gossip_topic | +0xE9B308 bytes 0..5 | 6 | HW, HO | `Day_UpdateNpcDailyFlags` (file +0x21AB4) |
| family_name | +0xE3CBB7 | 19 | HW | a name string; read by `Npc_GetDisplayName` and `Text_PostProcessControlCodes`, written by `ScriptVMOp_CommitMarriageToSpouseAndFireAchievements` (file +0x1E656). It lies inside `g_currentSceneContext` (+0xE3CB10, 0x370 B), which `Game_OnSceneUnload…` memsets. |

Villager fields that are **not** synced: +188/+192/+196 (room, x, y: NPC positions are local, v1), +20, +48 and +72..+88 (runtime state the loader resets), and +64 (actor pointer).

### Requests, town, festivals

| Region | Location | Size | Rule | Evidence |
|---|---|---|---|---|
| requests | +0xE9AC50 | 1,332 | HW | g_npcDailyRequestArray + reward popup + throw templates + sub-event words (file +0x1E028) |
| today_request_npc | +0xE98DE4 | 4 | HW, HO | g_dailyRequest_todayActiveNpcId |
| prince_points | +0xE9AC08 (+0 PP, +4 tourists) | 8 | SUM u32 | PrincePointMenuState_t; `Calendar_TimeAdvance` adds shipping PP and +1 tourist |
| prince_state | +0xE9AC10 | 24 | HW | rank, daily counter, license bits |
| effect_bits | +0xE9AC28 | 16 | BITS | party-join bits, festival-scheduled bitmap, effect-29 grants, festivals ordered |
| sakura_state | +0xE9ABF8 | 16 | HW | — |
| script_dword | +0xE9AC40 | 4 | HW | ScriptTask_FirstTimeInit |
| entity_registry | +0xE95D60 | 512 | HW | 64 × 8 B tile-object/furniture registry (file +0x1E6A6) |
| tame_ring | +0xE956A0 | 6 | HW | recent taming items |

House, farm, barn and storage upgrade levels and the fashion unlocks live in the game flags. The save's mirror bytes (file +0x219A7.., +0x21A44, +0x21AB0) are derived from the flags on save and are not synced.

### Barn and monsters

| Region | Location | Size | Rule | Evidence |
|---|---|---|---|---|
| monster_table | +0xE98FB0 | 7,200 | HW | g_MonsterFarmTable, 200 × 36 B, no pointers (MonsterFarm_RestoreFromSaveData memcpys it) |
| monster_bonus | +0xE7343C (in place) | 20,000 | HW | 200 × 100 B; `MonsterFarm_DecrementHpForSlot`, `Actor_OnDefeatedCleanup` |
| barn_names | `*(+0xE9ABE0) +0` | 251 | HW | g_farmMonsterMng (GameSystems_Init): 10 × 25 names + active count +250 |
| fodder | `*(+0xE9ABE0) +252` | 2 | SUM u16 | file +0x48 |
| boss_defeats | +0xE92F94 (in place) | 54 | MAX u8 | `Monster_TickBossDeathExplosionThenDefeat` |

### Records and encyclopedia

| Region | Location | Size | Rule | Evidence |
|---|---|---|---|---|
| sale_craft_records | +0xE6F100 | 4,296 | HW | 16 B + 1106 × 30-bit best sale prices + int[33] craft levels (file +0x20750) |
| item_discovered | +0xE94110 (in place) | 160 | BITS | crafting, pickups, shops |
| shipped_once | +0xE943B4 (in place) | 160 | BITS | ShippingBin_ProcessOvernight |
| fish_dex | +0xE98F88 | 16 | BITS | reset on festival day, so not OR |
| fish_biggest / fish_smallest | +0xE942AC / +0xE942F4 (in place) | 72 / 72 | MAX u16 / HW | `FishRecord_GetBestSize` |
| minimap_revealed | +0xE956B0 | 1,440 | BITS | `Minimap_BuildForMap`; saved only while `g_minimapTask` exists |

**Heap-pointer regions** (the base is re-read on every collect, and a NULL base is skipped): game_flags, clock, weather, item pages, farm tiles/soil/objects, search spots, villager records, barn names/fodder. Each of them is allocated once per loaded world. The engine treats a pointer change as a re-created object: a guest re-baselines that block and asks for a full snapshot; the host sends the new contents as changes.

## 2. Per-player (never replicated; the guest's copy goes to the sidecar)

| What | Location | Size |
|---|---|---|
| progression record (HP/RP, stats, level, XP) | `g_playerEquipmentBonus` +0xE7294C (actor stats+416) | 100 |
| skills | `*(actor +0x138)`, 40 × {level, xp} | 320 |
| equipment / backpack / rune pages | `*(+0xE6EED0) +0x00 / +0x08 / +0x10` | 11 / 60 / 30 slots |
| held item | actor +496 (save file +0x21A4C) | 28 |
| outfit, gender, watering can, status bit 0 | actor +488, actor +568 bit 0x8000000, ActorInner +1855, actor status_equip_flags & 0x400 | — |
| position, room, facing | actor +0x54/+0x58/+0x5C/+0x9C (save +0x2C..+0x31) | — |
| appearance change | `g_playerAppearanceCharId` +0xE9AC38 (effect 90) | 8 |
| player name | `g_saveSlotMetadata` (+0xE70990, rf4_sys.sav only); the guest's name goes in the sidecar | — |
| companions in party | `g_playerActor[1..2]`, save +0x32..+0x35, held +0x21A68.. | — |
| difficulty / sound flags | `g_globalGameStateFlags & 0x4000C780` (+0xE94F6C) | — |

**Companions are per-player.** Each PC runs its own party with its own AI and camera, and the save records the host's party only. The shared part (an NPC's outing counter +214, a monster's bonus record) is synced. Two players can recruit the same villager at once; v1 accepts that. Rune Medals and achievements live in `rf4_sys.sav`, not the slot, and are left alone.

## 3. Ephemeral / not touched

- `Save_SerializeMonsterFarm` roster: 27 × {actor+56, actor+64} live farm-monster positions (file +0x1D9D0), local.
- Scene context: +0xE98F68 (32 B scene NPC roster), +0xE98F98 / +0xE98FA0 (zeroed on scene unload).
- AnimEvent op 43 bytes and misc in-place words (file +0x2198C..+0x219A6, no live writer found).
- Flag mirrors (farm/room/barn/storage levels, fashion bits): derived from the game flags.
- Calendar work +0..+3 (seconds), +24..+47 (previous time), +48 (per-tick increment), +56 flags, +60 running byte (0 while this PC's menu or event stops the clock), +64 rolled-units mask, and the callback tables. All are per-PC.
- Weather +0x3C and the wind fields.
- Villager runtime fields and positions; actor pointers; the item slot back-pointers and slot flags (+28..+47).
- The save buffer's serialized copies themselves (+0xE728F8..+0xE94CA0, except the in-place rows above).

## 4. Map id and clock (for the player-state message and the time rule)

- **Current map:** `g_currentRoomId` +0x9EC578, a u16 in .data. It is the base (unswapped) room id that NPC schedules and MAPJ warps use. It is written only by `Game_BootMainWorld` (+0x832BD) and `Scene_FinalizeMajorTransition` (+0x140946), so it is cheap to read every tick. Per actor: Actor_t +0x54 (u16), which the serializer reads for save +0x2C.
- **Clock:** `*(*(+0xE96008) +0xB0)`: +0 seconds Q12 (rolls at 245,760), +4 minute, +8 hour, +12 day, +16 season, +20 year, +0x30 per-tick seconds increment (0x1000 = 1 s), +0x3C running byte.
  - **Advanced by** the task tick `Calendar_FastForwardForSleep` (+0x19BCF0; the name is historical). While the running byte is set it copies the time to +24.., adds +0x30 to the seconds, normalises, and fires the 8 per-hour callbacks at work +72 (and the 6:00 ones at +200) for every hour crossed.
  - **Hour-based game logic** is `Calendar_TimeAdvance` (+0x85630), the bottom-HUD task's tick. It handles 6:00 `Day_OnAdvance`, 8:00 `ShippingBin_ProcessOvernight` and 10/18:00 flag clears.
  - **Setting a time correctly:** `Calendar_SetAbsoluteDateTimeAndAdvance(u32[6])` (+0x19C1F0) writes the time with flag 0x10, so the previous time is kept and the next tick fires every crossed hour's callbacks. The clock region therefore carries `SSF_CUSTOM`, and mp.c should install a write hook that calls it with the merged {sec, minute, hour, day, season, year}.

## 5. Notes for mp.c (session use)

- **Join:** the host calls `ss_peer_join(p)`, then `ss_full_snapshot_for_peer(p, …)`. The buffer needs up to `ss_full_size()` bytes, about 140 KB, so the reliable channel must fragment. The guest applies it with `ss_apply_full`.
- **Every 6 ticks:**
  - guest: `n = ss_collect(out, cap)` → send to the host;
  - host: `ss_collect_for_peer(p, …)` for each guest. Every non-empty message must be delivered reliably and in order. The guest's ack counter detects crossing messages; on a crossing, the host echoes the bytes back so both sides converge.
- **Guest receive:** `ss_apply(msg, len, 1)`. **Host receive from guest p:** `ss_apply_from_peer(p, msg, len)`.
- **World unload/reload or title:** call `ss_reset()`. When `ss_need_full()` returns 1 on the guest, ask the host for a full snapshot.
- **Day change (sleep barrier):** every PC runs its own day change, which double-applies the SUM counters (shipping, fodder use).
  1. Guests stop collecting until the host's full snapshot arrives.
  2. The host calls `ss_rebaseline()`, then sends each guest a full snapshot. A full snapshot is absolute, so it also wipes the guests' own day-change deltas.

## 6. Conflict risks and open questions

1. **Container duplication (two players in one box).** Host_wins per byte resolves a same-window conflict to the host's bytes, but the item has already moved on both PCs:
   - **Same slot taken twice:** A and B both take slot k (both get the item, both clear the slot) → duplicate.
   - **Same stack, two withdrawals:** A takes 3 from a stack of 10, B takes 2 at the same time → the stack ends at 7 or 8 while 5 left → duplicate.
   - **Same empty slot filled twice:** A deposits into empty slot k while B deposits into the same slot → one deposit is overwritten, and that item is lost.
   - **Proposed fix (v1):** a per-container lock. The opener sends "box N open", and the others refuse to open that box until "closed". The menu open/close hooks are not located yet. Moving items between two different boxes is safe.
2. **The shipping bin is processed on every PC.** `ShippingBin_ProcessOvernight` (+0x5F000) runs from `Calendar_TimeAdvance` (call at +0x85710) when the clock passes 8:00, and from `Player_SleepInBed` (+0x1EF780). Each PC adds the bin's value to gold and PP and +1 tourist, and with SUM every PC's income is delivered → N× gold. **Guests must skip it** (hook both call sites on guests and return 0). The host's bin-empty and gold changes then replicate.
3. **Other daily logic** runs on every PC at 6:00 (`Day_OnAdvance`: crop growth, NPC flags, barn production and fodder, request rolls). It is harmless only because the host's full snapshot after the day change overwrites it. If one PC passes 6:00 outside the sleep barrier (staying up all night), the same double-apply applies to fodder and PP. Rule: day changes happen only through the barrier, or the guest skips `Day_OnAdvance`.
4. **Clock application:** writing minute/hour directly would skip the per-hour callbacks (NPC schedules, flag clears). Use the `SSF_CUSTOM` hook with `Calendar_SetAbsoluteDateTimeAndAdvance`. It also sets work +64 to 0xFFFF (all units "rolled"); whether that triggers extra day-level work in readers of +64 (`RuneMedal_PassiveTick` tests bit 2) is untested.
5. **Live crop visuals:** synced tile bytes change the data, but the loader also runs `Crop_FinalizeTickResolve` per tile. Whether a crop sprite on the current map refreshes without a map reload is untested.
6. **Loaded actors:** `npc_bonus` and `monster_bonus` hold only unloaded NPCs and monsters. A loaded one keeps its copy in actor stats+416, and writes it back when it despawns (`Save_SerializePlayerEquipment`), which then syncs. Two PCs with the same monster loaded each keep their own HP/level until it despawns.
7. **Event state:** request slot 0 bit 0x4 ("a town event was started") is shared through `requests`. While one player runs a sub-event, the other's talk starters are refused (docs/50 §6). That matches the "hold story triggers" plan, but a stale bit after a dropped session would block events. Also check that both PCs agree on +0xE9AC50 before `Script_VMOp_FinishCurrentSubEvent` runs.
8. **Uncertain classifications:**
   - **family_name (+0xE3CBB7):** probably the child's name; its owner block is memset on scene unload.
   - **tame_ring:** world state or per-player?
   - **minimap_revealed:** made shared, because only the host's save can persist it.
   - **The villager fields marked "—" in docs/35** (+6, +17, +18, +26, +56..58, +220..233) are synced but have no known meaning. If one turns out to be runtime state that changes every frame, it will churn host_wins traffic. The engine's stats (`conflicts`, `bytes_out`) will show it.
9. **Multi-bit REG_ fields** in the BITS-merged flag block: two different values written to the same field in one window can merge into a third value. This is rare, because story fields are written by events, which play on one PC.
10. **Not covered:** `rf4_sys.sav` data (Rune Medals, achievements, the farm/player names in the metadata).
