# Remote companions and mounts (`src/companions.c`, mount seating in `src/puppet.c`)

> **Purpose.** Each PC shows the other players' companions (up to 2 villagers or tamed monsters) and
> the monster they ride, next to their player puppet. A rider is drawn seated on its mount instead of
> being hidden.
> **Verified** 2026-10-20 by reading the RF4S.exe IDB (decompiler, disassembly, read-only). Every
> address is `RF4S.exe+RVA`. Nothing has run in the game yet.
> **Status.** `companions.c` and the changed `puppet.c` compile (`cl /W4`, no warnings). No code bytes
> are patched; 11 functions are checked by their first 10..16 bytes (`companions_install`), plus one
> more in `puppet_install`. mp.c / proto.h changes are listed in section 7 (not made yet).

## 1. How the game makes companions and mounts (research)

| Piece | RVA | What it does |
|---|---|---|
| `g_playerActor[3]` | +0xE15078 | 0 = player, 1..2 = companions. `g_companion2Actor` (+0xE15088) is index 2: chars 349..358 always go there. |
| `Actor_SpawnAtPos(parent, char, mode, x, y)` | +0x15A4E0 | the one actor factory. char < 48 -> `Npc_BuildCharNpcActorTask`; 48..253 and >= 359 -> `Actor_SpawnByCharId`; 254..348 -> `Npc_SpawnCharEventActor`; 349..358 -> inline build that runs `Companion_FinalizeInPartyAllocStatsAndGauge` and an AI script. mode bit 0 = preview flags (+572 \|= 0x50, which also disables the map-origin offset in the node sync), bit 1 = female (char 0 only), bit 2 = streaming guard. |
| `Npc_BuildCharNpcActorTask` | +0x15B340 | bare "char_npc": status 10 (0x8 \| 0x2 NPC), control \|= 0x1000710, InitStats/RecomputeAllStats, model (+2 swimsuit variant during `FLG_MIZUGI_FES`), widget, attack info; tick = `Npc_FinalizeTeleportAndNotify`. No NPC record, no schedule, no AI script. |
| `Actor_SpawnByCharId` | +0x15B510 | bare "char_monster": status 12 (0x4 wild \| 0x8), farm slot +486 = -1 (a3), model, idle clip, AttackInfo. Bosses 200..253 also switch the BGM and register the kill aggregate (unless mode bit 0). No AI script (that is `Actor_SpawnFromSpawnDescriptor` +0x1E9360). |
| NPC record table | +0xE9C490 (`g_gameGlobalsSlotTable.entries`) | -> `NpcRecord*[48]`; record +0x40 = the villager's `Actor_t*` while it stands on the current map (`NpcSchedule_TickActorSpawnAndPlace` +0x22BDF0 spawns it with `Actor_SpawnAtPos` when record +188 == room, sets record +20 bit 0x20). One actor per villager. |
| `Npc_RecruitAsCompanionAndStateClean` | +0x2282F0 | villager companion: streams in the record's actor, then `Companion_FinalizeInPartyAllocStatsAndGauge`. |
| `Companion_FinalizeInPartyAllocStatsAndGauge` | +0x15AB70 | the only place that puts an actor in `g_playerActor[]`: status \|= 0x202, control 0x40180, gauge task, equipment (`Npc_ReapplyEquipSlots` +0x15B070 -> `Player_OnEquipChanged` per slot). |
| `Actor_DestroyAndFreeResources` | +0x9EDC0 | default actor destroy. Runs `Save_SerializePlayerEquipment` unless +572 bit 0x40; clears the `g_playerActor` slot only when status 0x200. |
| `Save_SerializePlayerEquipment` | +0xAE750 | player -> `g_playerEquipmentBonus`; else farm slot +486 >= 0 -> `g_saveBuffer_farmMonstersBlock[slot]`; else status 0x2 and char < 27 -> `g_saveBuffer_npcsBlock[char]` (+0xE729B0, 27 x 100 B); else nothing. `Task_MarkForDestruction` (+0xA17A0) calls it too. |
| `Actor_PreTickFrameCleanupAndDecay` | +0x9FC90 | default pre-tick; fires `Map_TriggerZoneTestAndFire` for actors with `(status & 0x2A) == 0xA` (NPCs) that move. |

**Riding.** `Player_BeginMountTransitionAndInstallTickAndAnchor` (+0xA4B70), on the rider: status
+0x10 \|= 0x4000, rider +0x108 = mount, task tick = `Player_TickMounted` (+0x1796B0), node +128 =
`Sprite_RecomputeBillboardBasisFromAnchorMatrix` (+0xA4FC0), node +152 = rider, node flags \|= 0x2000
and 0x4, clip = anim_base + 32 (state 33). On the mount (+0x15D5F0, unnamed): status \|= 0x8000, mount
+0x108 = rider, tick = `Actor_TickHeldByCarrier` (+0x15D950), which copies the rider's x/y, facing
+0x9C/+0x9E and z = 0 every tick and picks the mount's clip from the rider's velocity.

**The seat.** The draw-list walk (`Engine_TickFrame_WithPacing` -> +0x1B9080, after the tick chain)
calls each node's +136, then +128, then the type function, then +144. The +128 callback reads
(node+152)->+0x108 = the mount, requires rider status 0x4000, and sets the rider node's translation
to the mount's signal slot (+0x250) floats +196..+204 and its basis to the slot's +160 matrix rotated
by (0, 90, 0). It clears node +128 itself when the mount pointer or the 0x4000 bit is gone. So the
rider is seated by copying the rider-side links; no physics or tick is needed.

## 2. Message (`MsgCompanions`, proto type `M_COMPANIONS`, unreliable, every 2 frames)

Header 8 B + `count` x `CompState` 56 B (max 176 B). `count` 0 is sent too (the companions left).

| Off | Header field | |
|---|---|---|
| 0 | u8 type, u8 from | from = sender's player index (the host rewrites it when relaying, as `M_PLAYER`) |
| 2 | u16 seq | sender's `mp_tick()` at capture |
| 4 | u16 map | `g_currentRoomId` |
| 6 | u8 count, u8 version | version `COMP_VER` 1 |

| Off | `CompState` field | Source |
|---|---|---|
| 0 | u8 slot | 0 / 1 = `g_playerActor[1]` / `[2]`, 2 = the mount when it is in neither |
| 1 | u8 gen | +1 when the actor in that slot changes (the receiver respawns) |
| 2 | u16 char_id | actor +0x08 |
| 4..19 | i32 x, y, z, depth | +0x58, +0x5C, +0x50, +0x60 |
| 20 / 22 | u16 facing / model_yaw | +0x9C / +0xA2 |
| 24 / 26 | u16 anim / action_state | +0x1D0 / +0x1CC |
| 28 | f32 anim_time | model +392 |
| 32 / 34 | i16 rate_q8 / u16 scale | model +384 x 256 / +0x88 |
| 36..43 | u16 model_res, model_base, anim_base, outfit | +0x1D8, +0x220, +0x222, +0x1E8 |
| 44..49 | u16 weapon, shield, accessory | stats +180/+182/+184 (villagers only) |
| 50 | u8 flags | `CSF_HIDDEN` 1 (node bit 0), `CSF_LOOP` 2, `CSF_MOUNT` 4 (the sender rides it), `CSF_VILLAGER` 8 |
| 51 | u8 equip_hide | `PEQ_*` of the three held models |
| 52 / 53 | i8 tile_x / tile_y | +0xCC / +0xD0 |
| 54 | u8 reserved[2] | |

Three entries, not two: the ridden monster can be a barn monster outside the party.

## 3. Receiver: companion puppets

Made with `Actor_SpawnAtPos(g_gameMainTask, char, 0, x, y)`; then:

| Change | Why |
|---|---|
| status &= ~(0x2 \| 0x4 \| 0x200 \| 0x4000); farm slot +486 = -1 | `Save_SerializePlayerEquipment` becomes a no-op on every destroy path (a villager puppet would otherwise overwrite `g_saveBuffer_npcsBlock[char]`, the local villager's saved record); no trigger zones; not wild; never treated as party |
| control \|= 0xC0 | not culled, not destroyed by the camera-range test |
| task +0x30 = `Actor_PreTickFrameCleanupAndDecay`, +0x38 = empty, +0x40 = `Actor_SyncSceneNodeTransformAndAnim` only, +0x50 = wrapper; actor +0x48 = empty | no AI / schedule / `Npc_FinalizeTeleportAndNotify`; no physics; no HitTask registration (no push, damage, talk, interact) |
| killed with task flag 0x100 | `Task_MarkForDestruction` is not used (it serializes, though that is a no-op now) |

The destroy wrapper calls `puppet_mount_gone(actor)`, releases the extra clip refs, frees the entry,
then the original destroy. Clip, model and held-model handling are puppet.c's (load new clip, apply,
release old; `Resource_AttachToTask(actor, model_res, 1)` when `model_res` differs; villagers' held
models through `Actor_EquipStartingItemByNpcParam(actor, id, 0, NULL, 0)`, monsters keep the models
`Actor_SpawnByCharId` gives them). Interpolation: 16-message ring, 6 sender ticks behind, 5% drift
correction, no extrapolation, jumps over 64 units snap.

**When.** A slot is shown while: field ok here, the peer's newest message is < 90 frames old, its map
is this room, **the peer's player puppet exists** (`puppet_actor`, so companions appear and vanish
with it, also on map changes), the sampled message holds the slot, and the char is supported.

**Char ids.** 1..47 villagers, 48..199 and 359..391 monsters. Skipped: 0, bosses 200..253 (BGM and
kill-aggregate side effects), 254..358 (event actors; 349..358 join the party). A skipped companion
is simply not shown.

**Villager rule (v1): not shown while that villager has an actor on this PC** (record +0x40 set: on
this map, or this player's own companion). Reason: one actor per villager is what every NPC system
assumes (record, schedule, scripts looking actors up by char id); a second Forte next to the local
one would also be confusing. When the local villager leaves the map the puppet appears; when she
arrives it is despawned the same tick. Villager puppets are also **despawned** (not hidden) while a
scene runs here, so no event script can find a second actor with that char id. Monster puppets are
only hidden during scenes. Echo mode ignores the presence check (section 6).

## 4. Mount seating (puppet.c)

`PuppetState` v3 (still 64 B): reserved bytes 59..63 become `u16 mount_char` (char id of the ridden
monster, actor +0x108 +0x08, while `PST_RIDING`) + `u8 reserved[3]`. `PUPPET_STATE_VER` 3 (v2 states
are ignored).

`companions_tick` tells puppet.c which companion puppet of a peer has `CSF_MOUNT`
(`puppet_set_mount`). In `puppet_tick`, while the state has `PST_RIDING` and that actor's char id
equals `mount_char`, the body is seated like the game seats the player: body +0x10 \|= 0x4000, body
+0x108 = mount, node +152 = body (old value kept), node flags \|= 0x2000 (cleared again only if we
set it), node +128 = `Sprite_RecomputeBillboardBasisFromAnchorMatrix`. The rider's streamed clip is
already the riding pose (anim_base + 32). Unseat (riding ends, mount changes, mount despawned or
destroyed, body despawned or destroyed) reverses all of it. A rider without a mount puppet (char
skipped, stream missing, mount has no signal slot) is hidden as before.

## 5. Safety

- Nothing patched. Checked bytes: `Actor_SpawnAtPos` (12), `Npc_BuildCharNpcActorTask`,
  `Actor_SpawnByCharId`, `Actor_PreTickFrameCleanupAndDecay`, `Actor_SyncSceneNodeTransformAndAnim`,
  `Resource_AttachToTask`, `Actor_EquipStartingItemByNpcParam`, `Actor_DestroyAndFreeResources` (16
  each), `Actor_ApplyAnimArchiveToWidget`, `nsFileArchive_Load`, `nsFileArchive_Release` (10 each);
  puppet.c adds `Sprite_RecomputeBillboardBasisFromAnchorMatrix` (16).
- Never touched: `g_playerActor[]`, NPC records, kill list, companion gauges, save blocks, HUD.
- NULL-safe outside a world: capture and tick return early unless `g_playerActor[0]`,
  `g_currentMapTask` and none of `g_globalGameStateFlags` 0x800000 / 0x401000 (and 0x8000000 for the
  field) hold; every pointer read is checked.
- Teardown: `companions_world_unloading` only drops links; each actor's destroy wrapper frees its
  entry and unseats any rider before the actor's memory goes.

## 6. Testing with one game (`mode=local`)

`companions_local_echo(on, 30, 32 << 12)` captures this PC's companions every frame and feeds the
30-frame-old capture (every 2nd frame) to peer 1 shifted 32 units right, the same delay and shift as
`puppet_local_echo`, so the echo rider and its echo mount line up. The villager presence check is
skipped in echo mode (your own companion is always "present"): a duplicate of your villager companion
walks beside the echo.

Test order:
1. A monster companion: the echo should get a copy that walks/attacks/idles in step (log
   `companions: peer 1 slot 0 char N spawned (monster, ...)`). Hit it: nothing should happen (no
   volumes). Leave the map: it goes with the echo puppet.
2. Ride it: `puppet: rider seated on char N`; the echo Frey/Lest should sit on the echo mount. Check
   seat height and orientation on a small (e.g. 0x53), large (0x49) and special (0x61) mount.
   Dismount: `rider unseated`, echo stands again.
3. A villager companion: copy beside the echo with weapon; enter a building with a scene: it is
   despawned and comes back. Save the game while the echo copy exists, reload, check the villager's
   record (HP / equipment) is unchanged.
4. Two real games (later): companion villager standing in town on the other PC must not get a copy.

## 7. Changes needed elsewhere (not made)

**proto.h**: `#include "companions.h"`; append `M_COMPANIONS` after `M_MONSTER`; `PROTO` 8 -> 9
(`PuppetState` v3 and the new message).

**mp.c**: `#include "companions.h"`, then:

1. install, after `puppet_install()`:
   `if (!companions_install()) mp_log("companion puppets disabled (unexpected code bytes)");`
2. `session_frame`, after the `M_PLAYER` send block:
   ```c
   if (ready && s_tick % COMP_SEND_EVERY == 0) {
       MsgCompanions mc;
       int n = companions_capture(&mc);
       if (n > 0) {
           mc.type = M_COMPANIONS; mc.from = (uint8_t)s_me;
           if (cfg.mode == MODE_HOST) { for (i = 1; i < MAX_PEERS; i++) if (s_peer[i].synced) send_to(i, 0, &mc, n); }
           else if (s_guestSynced) send_to(0, 0, &mc, n);
       }
   }
   ```
   and right after `GUARDED("puppet", puppet_tick());`: `GUARDED("companions", companions_tick());`
3. `handle_msg`:
   ```c
   case M_COMPANIONS:
       if (len >= COMP_MSG_HDR) {
           MsgCompanions *m = (MsgCompanions *)msg;
           int from = cfg.mode == MODE_HOST ? peer : m->from, i;
           if (from < 0 || from >= MAX_PEERS || from == s_me) break;
           if (cfg.mode == MODE_HOST) {   /* relay to the other guests */
               m->from = (uint8_t)peer;
               for (i = 1; i < MAX_PEERS; i++) if (i != peer && s_peer[i].synced) send_to(i, 0, m, len);
               if (!s_peer[peer].synced) break;
           } else if (!s_guestSynced) break;
           if (options_get(OPT_SHOW_PLAYERS)) companions_on_message(puppet_slot(from), m, len);
       }
       break;
   ```
4. Next to every `puppet_world_unloading()` call add `companions_world_unloading();`, next to every
   `puppet_forget_peer(x)` add `companions_forget_peer(x);` (the `apply_options` show-players loop and
   the disconnect in `pump_network`).
5. `local_frame`, after the `puppet_local_echo` line:
   `companions_local_echo(ready && options_get(OPT_SHOW_PLAYERS), 30, 32 << 12);`
   and after `GUARDED("puppet", puppet_tick());`: `GUARDED("companions", companions_tick());`
6. build.bat: add `src\companions.c`.

**DESIGN.md**: section 7 riding sentence and the `PuppetState` table (v3, `mount_char` at 59,
reserved[3] at 61); section 4 message list; section 15 structures (`g_npcRecordTable` +0xE9C490,
`g_saveBuffer_npcsBlock` +0xE729B0, rider/mount fields above).

## 8. Not handled (v1) / open

- Boss and event-char companions are not shown; a rider on one is hidden.
- A barn monster ridden on the farm, or a companion monster that also stands in this PC's barn,
  appears twice (the local barn copy and the puppet).
- The mount's clip comes from the sender's `Actor_TickHeldByCarrier`; it is streamed, not derived.
- Node flag 0x2000 on the rider is copied from the game without knowing what reads it.
- `Npc_BuildCharNpcActorTask` picks the swimsuit model from this PC's festival flag; the streamed
  `model_res` overrides it on the first tick.
- Companion HP/KO state, emotes, voice and effects (spells, attack fx) are not replicated.
