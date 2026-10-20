# Puppet: the other player's body (`src/puppet.c`)

> **Purpose.** How a remote player is shown on this PC: a real player actor that is outside the
> party array, does nothing by itself, and copies received position, facing, model and animation.
> **Verified** 2026-10-20 by reading the RF4S.exe IDB (decompiler and disassembly, read-only). Every
> address is `RF4S.exe+RVA`. Nothing here has run in the game yet; see "Test first".
> **Status.** Code compiles (`cl /W4`, no warnings). No exe bytes are patched: all behaviour comes from
> replacing the puppet task's own hook pointers. `puppet_install` checks the first 10 bytes of every
> function it calls.

## 1. Design in one paragraph

`Player_CreatePlayerActorTask` (+0x164980) builds a complete player body (model 1217, clip set,
stats, item pages, hit volumes, effect belts) and puts it in the first free `g_playerActor` slot.
The puppet code calls it, then **puts the party arrays back as they were**, so the body is not in
`g_playerActor[]` (+0xE15078) or the party ActorInner array (+0xE15090). Everything that loops over
the party (monster targeting, camera focus, party HUD, save, sleep, companions, the
`Actor_DestroyAndFreeResources` slot scan) never sees it, and no companion loses its slot. It then
replaces the task's pre-tick, state tick, post-tick and destroy hooks, so the body has no input, no
physics, no hit volumes and no triggers, and only renders.

## 2. Actor transform (research item 1)

| Field | Offset | Notes |
|---|---|---|
| world x / y | +0x58 / +0x5C | i32 Q12 (`>>12` = world unit, 8 per tile). Ground plane. |
| height | +0x50 `height_off_z` | i32 Q12, negative = up, 0 = on ground. The sync adds it to the node's Y. |
| draw depth | +0x60 `pos_z` | i32 Q12, added to the node depth (`+307200` base). |
| render offset | +0xCC / +0xD0 | i32 whole units; render x = `world_x + ((tile_x - map.work[11]) << 12)`. `Player_PostTick` sets +0xD0 = −2 with the boots effect bit 0x200. |
| facing | +0x9C `facing_yaw` | u16, 65536 = 360°; the sync builds the node rotation from it (`× 0.005493°`). |
| tilt | +0xA2 `model_yaw_deg` | u16, X-axis tilt added in the sync. |
| velocity | +0x70 / +0x74 / +0x78 | Q12; physics only (`Actor_IntegrateMotionAndFacing` +0xA0A70, called from `Actor_PostTickEnvironmentalAndStatusDamage` +0xA0530). The renderer never reads it. |
| scale | +0x88 / +0x8C / +0x90 | Q12; 4096 Lest, 3904 Frey (`Player_SetCharacterVariantLestOrFrey`). |

**What the renderer reads:** `Actor_SyncSceneNodeTransformAndAnim` (+0xA0F60) copies x, y, height,
depth, the render offsets, facing, tilt and scale into the scene node (`actor+0x18`: node +0x20
rotation, +0x50 translation float, +0x60 scale) and ticks the model animation
(`Sprite_Tick3DAnimations_Type1` +0x1BAD90). It also asks for the shadow
(`Actor_ShouldDrawShadowThisTick`). It subtracts the map origin from the current map task's
work[11]/[12], which is the same on both PCs on the same map.

**What physics owns:** velocity, `field_94` friction, the airborne fall
(`Actor_TickAirborneFallPhysics` +0xA99C0), tile collision: all inside the player state ticks and
`Actor_IntegrateMotionAndFacing`. The puppet runs none of them, so writing x/y/height each tick is
final.

## 3. Animation (research item 2)

- **The current clip is a file-table index at `actor+0x1D0`.** 122 of the 124 calls to
  `Actor_ApplyAnimArchiveToWidget` (+0x1B6390) store the index there first (scanned 30 instructions
  back from each call; the two exceptions are action-effect tasks, not the player). Player code does
  `actor+0x1D0 = anim_base(+0x222) + k; arc = nsFileArchive_Load(index, 0x40); Actor_ApplyAnimArchiveToWidget(actor+0x20, arc)`
  (for example `Player_AnimEndTransition` +0x16F8C0). Archives are refcounted:
  `nsFileArchive_Load` (+0x241A50) increments, `nsFileArchive_Release(index, 0)` (+0x241B80)
  decrements. `Actor_ClearCurrentAnimAndReset` (+0x9FA10) releases `+0x1D0` and zeroes `+0x1CC/+0x1D0`;
  the destructor does the same.
- **`actor+0x1CC` `action_state`** is the player sub-state (1 idle, 14 holding, 23 interaction lock,
  24/25 swim/carry, 27 combat ready, 33 mounted...). The sync reads it only for a tilt rule (states 11
  and 13). The puppet copies it.
- **Model playback state** (model = `actor+0x20`, `GfxCtrNode_t`, type 1), from
  `Sprite_Tick3DAnimations_Type1`:

  | Offset | Meaning |
  |---|---|
  | +8 | flags: bit 0 hidden, bit 1 (0x2) paused, bit 2 (0x4) **loop**, bit 3 (0x8) clip ended |
  | +168 | bound clip archive |
  | +368 / +376 | primary / secondary animation object |
  | +384 | **rate** (float, frames per tick; `Player_AnimEndTransition` writes 1.0) |
  | +388 | previous time |
  | +392 | **current time** (float); the IDB names it `anim_frame` |
  | +396 / +400 | secondary rate / time (not replicated) |

  Each tick: `time += rate`; past the clip end it wraps (loop) or clamps and sets bit 0x8; then the
  pose is sampled. `Actor_ApplyAnimArchiveToWidget` resets the time to 0 and keeps a non-zero rate.
- **Replay on the puppet:** when the received clip index differs, load it, apply it to the puppet's
  model, then release the old one (load first so a shared archive never drops to zero refs). Every
  tick write `rate` and `time − rate` so the post-tick's own advance lands exactly on the received
  time, and copy the loop bit. Each body also holds an extra ref on its last 16 clips, so clips of the
  other gender (not held by the local player) are not reloaded from disk on every change.
- **Gender and outfit can change at any time.** The creator always attaches model 1217 (Lest) and
  sets `control_flags` (+0x238) `0x80000C0` (0x8000000 = Lest). `Player_SetCharacterVariantLestOrFrey`
  (+0x166060) switches bit 0x8000000, `model_res_id` +0x220 (1217/1233), `anim_base_id` +0x222
  (14497/14255), the outfit base +0x22C (1218/1234) and the scale; `Actor_ApplyNpcOutfitVariant`
  (+0xA49B0) attaches `outfit ? outfit_base + outfit − 1 : model_res_id` with
  `Resource_AttachToTask(actor, index, 1)` (+0x9F100) and stores the outfit in +0x1E8. So the puppet
  receives the resolved, attached model index (`actor+0x1D8`, written by `Resource_AttachToTask`)
  plus those fields and re-attaches when it differs. That covers gender, outfits and the
  "change appearance" transforms (`Player_TransformToCharacterById`) the same way. The
  two global side effects of `Player_SetCharacterVariantLestOrFrey` (the shop customer icon and the
  minimap player icon) are avoided by not calling it.
- **Held item / weapon model:** not done. The weapon in hand is built by `Player_OnEquipChanged` (+0xB2570)
  from the equipment page behind ActorInner +1656 (`Actor_ReapplyEquipmentAndRecomputeStats`
  +0x16CF80); the puppet's pages are the local player's (the creator copies `g_itemDatabase`
  pointers), and that path also refreshes HUD previews. A v2 would give the puppet a cloned equipment
  page holding only the remote's weapon (as `build_guest_pages` in mp.c did) and call
  `Player_OnEquipChanged`. `PuppetState.weapon` already carries stats +180. `actor+0x1F0`, which
  DESIGN.md §10 lists as the held item, is cleared by the food-buff timer in
  `Actor_PreTickFrameCleanupAndDecay`, so it looks like the eaten-food record; not used.

## 4. Making the body inert (research item 3)

The task scheduler (`Task_RunTickChain`) calls `+0x30` pre-tick, `+0x38` tick, `+0x40` post-tick
with the work buffer (the Actor_t), **only while `+0x38` is non-NULL**. `Task_RunChainDestroyPhase`
calls `+0x50` as `(work_buffer, ...)`.

| Hook | Player original | Puppet | Why |
|---|---|---|---|
| task +0x30 | `Player_PreTick_InputMirrorRunFlagAndPassives` +0x165060 | `Actor_PreTickFrameCleanupAndDecay` +0x9FC90 only | The player pre-tick copies the pad block into ActorInner, charges RP, and calls `Player_TickFacingTileActAndTriggers` (+0x1657F0), which registers the interact/tool hit volumes (5 calls to `HitTask_RegisterChildTaskInChannels` +0x243000) and fires the facing-tile actions and the map trigger zones and exits (`Map_ScanFacingTileTriggers`, `Map_TriggerZoneTestAndFire`, `MapTriggerZone_HandlePlayerExitAndSound`). The plain actor pre-tick keeps culling relink, stale-pointer cleanup and timers; its trigger-zone code is gated on `(status_equip_flags & 0x2A) == 0xA`, and a player has 9. |
| task +0x38 | `Player_AnimEndTransition` → the state machine (`Player_TickIdle`, `Player_TickWalking`, ...) | empty function | no input, movement, attacks, tool use, pickups |
| task +0x40 | `Player_PostTick_StatusDamageAndFloatingWidget` +0x165D10 | `Actor_SyncSceneNodeTransformAndAnim` only (skipped while culled; hidden while dying or when told to hide) | The player post-tick calls `Actor_PostTickEnvironmentalAndStatusDamage`: motion integration, poison/heat damage, status damage, starvation, and **the registration of the three body volumes (+0xE8/+0xF0/+0xF8) into the hit system**. Hit detection (`HitTask_Tick` +0x243260) only tests volumes registered in the current frame, so an unregistered body cannot push, be pushed, deal or take damage, or be found by interact checks. |
| task +0x50 | `Player_DestroyPlayerActorTask` +0x164FE0 | wrapper around it | see below |
| actor +0x48 `cb_anim_end` | `Player_AnimEndTransition` | empty function | outfit swaps and other code call it; it would restart the player state machine |

**Destroy wrapper.** The original zeroes `g_playerActor[inner+8]` (inner+8 = the slot the creator
used, which may belong to a companion now), runs `Actor_DestroyAndFreeResources` (+0x9EDC0), which calls
`Save_SerializePlayerEquipment` (+0xAE750) for any actor with status bit 0x1 (writes the puppet's
stats into the local player's 100-byte record `g_playerEquipmentBonus` +0xE7294C), and runs
`Player_ClearEquippedToolSprites` (+0x1681A0), which marks the HUD's tool sprites
(`g_fMenuTask` +0xE94FD8 work[185]/[186]). The wrapper snapshots both party arrays and the record,
sets `g_fMenuTask` to NULL for the call, and restores all of it afterwards. It then releases the
body's extra clip refs. (Setting `misc_combat_flags` 0x40 would also skip the serialize, but the sync
then stops subtracting the map origin, so it is not used.)

**Not in the party array, so also:**
- monster targeting, the camera (`Camera_TickFrame`) and the party HUD scan `g_playerActor[0..2]`;
- `rf3BackupSaveDataBuild` and `Sleep_RestPlayerAndVillagers` serialize party actors only;
- `Actor_RecomputePerFrameVisibilityFlags` (+0x9FA80) never culls or auto-destroys it, because the
  creator sets `control_flags` 0x80 (skip the room check) and 0x40 (skip the range test).

**ActorInner +0x758** gets 0x40108 (input locked) as a backstop in case any player code reaches it.

**Footsteps:** clip events run through `actor+0x100` (`anim_bind`), armed only by
`Player_StartAnimSequence`; the puppet does not arm it, so no footstep or clip sounds.

## 5. Spawn, despawn, field ready, map id (research item 4)

- **Current map:** `g_currentRoomId` +0x9EC578 (u16). It is the base room id, written only by
  `Game_BootMainWorld` and `Scene_FinalizeMajorTransition` (ids < 64 masked `& 0xFFFC`, so seasons
  share an id); NPC schedules, warps and the minimap use it. Maze floors are separate ids (442..453).
  (The IDB comment on it records the old misleading name `g_activeInputContextId`.)
- **World ok:** `g_playerActor[0]`, `g_currentMapTask` +0xE15188, and none of
  `g_globalGameStateFlags` (+0xE94F6C) 0x800000 (arriving), 0x400000 / 0x1000 (the bits gameplay code
  tests as "not in game").
- **Field ok:** world ok and no fade (0x8000000). A body is spawned after 10 field-ok ticks in a row,
  when the peer's newest state is under 90 ticks old, says `PST_IN_FIELD` and has my room id.
- **Despawn** (task flag 0x100; the destroy runs in the next destroy phase): field not ok (map exit
  fade, arrival, sleep, title), the peer on another room, or stale. Re-spawning is cheap: the model and
  most clips are already loaded by the local player (refcounted).
- **Hidden, not despawned:** while a scene runs here (`g_currentScene` +0xE98FA8) or the sender's own
  body is hidden (node flag bit 0). The sync clears bit 0 every frame; the post-tick sets it again
  after the sync, and the renderer runs after the tick chain.
- **Parent task:** `g_gameMainTask` +0xE12878, as the old guest body. The body survives map loads by
  itself, which is why it is despawned on the fade.
- **`puppet_world_unloading`** drops the peer links only. The game destroys the task tree; the
  wrapper still runs per body and frees its entry.

## 6. Companions (research item 5)

The creator picks the first NULL of `g_playerActor[0..2]` and, when all three are set, writes index 3,
which is `g_partyInner[0]` (the arrays are adjacent). So before the call the puppet code frees slot 2
when slots 1 and 2 are both taken, and after the call restores both arrays exactly. Companions keep
working, up to 2 puppets plus 2 companions exist at once (the body table holds 8), and party code
never sees a puppet. `Player_DestroyPlayerActorTask`'s slot clear is undone by the wrapper.

## 7. Network state and smoothing

`PuppetState` is 64 bytes, packed, versioned (`PUPPET_STATE_VER` 1): seq, room, flags, position,
height, depth, render offsets, facing, tilt, clip index, action state, clip time (float), rate (Q8),
model index, base model, clip base, outfit base, outfit, scale, weapon, and 10 reserved bytes.

Per peer: a 32-entry ring keyed by an unwrapped seq. A playback clock advances one sender tick per
local tick, aims 4 ticks behind the newest state, corrects 5% of the error per tick, snaps past 30
ticks of error and never extrapolates. Position, height, depth and facing (shortest arc) are
interpolated between the two states around the clock; jumps over 64 units snap (warps). Discrete
fields come from the nearer state; the clip time is interpolated when both states play the same clip
forward.

## 8. Expected bytes (`puppet_install`)

| Function | RVA | First 10 bytes |
|---|---|---|
| `Player_CreatePlayerActorTask` | +0x164980 | `41 56 48 83 EC 40 B2 3E E8 43` |
| `Player_DestroyPlayerActorTask` | +0x164FE0 | `48 89 5C 24 08 57 48 83 EC 20` |
| `Actor_PreTickFrameCleanupAndDecay` | +0x9FC90 | `48 89 5C 24 18 48 89 74 24 20` |
| `Actor_SyncSceneNodeTransformAndAnim` | +0xA0F60 | `40 55 56 57 48 8D 6C 24 E0 48` |
| `Actor_ApplyAnimArchiveToWidget` | +0x1B6390 | `48 85 C9 0F 84 6B 03 00 00 55` |
| `nsFileArchive_Load` | +0x241A50 | `48 89 5C 24 08 48 89 6C 24 10` |
| `nsFileArchive_Release` | +0x241B80 | `40 53 57 41 56 48 83 EC 40 48` |
| `Resource_AttachToTask` | +0x9F100 | `48 89 5C 24 08 48 89 74 24 10` |

## 9. Test first (uncertain parts)

1. **Creation outside the party:** the log line "body spawned (creator used slot N, restored)"; then
   check that a companion in slot 1/2 still follows and fights, and that the party HUD shows no extra
   member.
2. **Animation replay:** the puppet should play the same clip in step (time written as `t − rate`).
   If it stands in a bind pose, the clip index or the rate path is wrong; if it plays at double speed,
   something else advances the model.
3. **Destroy wrapper:** walk through a map exit (fade → despawn) and check the local HP/RP/level
   don't change and the HUD tool icon stays.
4. **Gender/outfit swap:** a mirror of a Frey save should show Frey (model 1233, scale 3904); change
   outfit and see the puppet follow.
5. **Monsters ignore it, no push:** walk through the puppet; let a monster attack near it.
6. **Archive refs:** many clip changes over a long session should not grow memory (16 kept per body).

## 10. Not handled yet

- Weapon/tool in hand, face/secondary animation slot, effect belts (`EffectBelt_Spawn` children of
  the puppet task, created by the creator, left as they are).
- No minimap icon or name tag for the puppet.
- Riding (`status_equip_flags` 0x4000 mounts the rider on the monster): the puppet would show the
  riding clip without the mount.
