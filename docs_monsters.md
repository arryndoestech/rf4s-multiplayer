# Shared monsters (`src/monsters.c`)

> **Purpose.** Players on the same map see and fight the same field/dungeon monsters: one PC (the map
> authority) simulates them, every other PC on that map shows mirrors driven by a stream, hits go to
> the authority, monster attacks go to the victim, and kills arrive everywhere.
> **Verified** 2026-10-20 by reading the RF4S.exe IDB (decompiler, disassembly, read-only). Every
> address is `RF4S.exe+RVA`. Nothing has run in the game yet.
> **Status.** `monsters.c` compiles (`cl /W4`, no warnings). No code bytes are patched. Two `E8` call
> sites are redirected with `hook_call`, one task tick pointer is swapped at runtime, and 22 called
> functions are checked by their first 10 bytes. It needs one small export from `pvp.c` (section 7).

## 1. How the game spawns field monsters (research)

| Piece | RVA | What it does |
|---|---|---|
| `gate_mng` task | spawned in `Game_BootMainWorld` (+0x83200..+0x8324F) | work 0x78 B (`GateMng_Init` +0x1E61D0 stores it in `g_activeKillAggregateList` +0xE9ABE8, `GateMng_OnDestroy` clears it). Tick (+0x38) = `Encounter_TickMonsterSpawnSlots` (+0x1E6240). Work +0x68 = the task itself (+0x8322C). |
| `Encounter_TickMonsterSpawnSlots` | +0x1E6240 | each frame: reaps dead gate slots (+0/+8) and kill-list slots (+16..+95, `--count` at +97); when the spawn request +98 is set (and +100 countdown is 0, `GF_FLG_QUEST_GEN_STOP` clear) it loads the room's `Gen` archive, weighted-picks one gate per pattern (one LCG step each), places it with `Encounter_SpawnMonsterFromTemplate` into gate slot `+96++`, scales its level, and **clears +98**. Otherwise (maps 442..453) `ProcDungeon_SpawnRoomContentsByCellType`. |
| `Scene_FinalizeMajorTransition` | +0x140F95..+0x140FDF | on every map load: +98 = room id, +96 = 0, +100 = delay, all 12 slots = NULL. |
| `Encounter_SpawnMonsterFromTemplate` | +0x1E5990 | spawns the gate actor and a behaviour child task (`MonsterBehavior_TaskInit`, tick `Companion_TickAI` +0x1E7870); returns the behaviour **work**: +0 gate actor, +16.. gate tables, +144 = the gate's 10 monster slots, +225 count. |
| `Companion_AcquireTarget` (misnamed: the gate's wave spawner) | +0x1E8CE0 | `Actor_SpawnFromSpawnDescriptor` into the first free kill-list slot AND the gate's own list (+144); random position, roster, level, `Monster_PlaySpawnEntryFxAndSfx`. Map cap: count +97 < 10. |
| `Monster_SpawnMinionAtActorPosition` | +0x1E5B80 | AI op 0x42: a minion goes into the kill list and into the owning gate's list. |
| `Actor_SpawnFromSpawnDescriptor` | +0x1E9360 | `Actor_SpawnAtPos` (+0x15A4E0) + the AIBN script task (`MonsterScript_SpawnTaskAndLoadScript` +0x1C6120, ctx = script task work, back pointer actor +0x128) + a random facing. |
| other kill-list writers | `Monster_SpawnLeveledAndTrackInKillList` +0x138C80 (effect summons: boss minions), `ProcDungeon_SpawnRoomContentsByCellType` +0x1E6EE0 (maze monsters, chests, maze bosses) | |

Spawning is RNG-driven at every step (gate pick, gate position, roster pick by time of day, spawn
point and radius, level), so two PCs never produce the same monsters by themselves.

## 2. The id scheme (decided)

**id = the authority's game slot, plus a generation byte.**

- id 0..9 = kill-list slot `gate_mng +16 + 8*id`; id 10/11 = gate slot 0/1 (`gate_mng +0/+8` → behaviour work +0).
- `gen` (1..255) is bumped by the authority each time a new actor appears in that slot; a mirror
  is replaced when the generation changes, and late states of a killed (id, gen) are ignored.
- **Which monsters are shared:** gate actors, and kill-list actors that were in a live gate's list
  (+144) when first seen. Tracking is sticky (a monster stays shared after its gate dies). This
  takes in gate waves and their AI-op minions and leaves out boss summons
  (`Monster_SpawnLeveledAndTrackInKillList` never touches a gate list), scripted spawns and the maze.
- Filter (`share_filter`): char 48..253 or 359..391, not 141..143 (chests), flags without 0x800
  (boss/chest class), 0x10000 (defeat runs an event), 0x200 (companion), 0x1 (player).
- Evidence the slots are stable: the slots are only written by the spawners above and cleared by
  the reaper (and by the map-load reset); nothing compacts or reorders them.

Rejected alternatives: spawn-point index (the gate position and the monster's spawn point are
random picks), roster index (a roster row can be picked many times), actor serials (per-PC heap
addresses).

## 3. Roles

**World gate.** Nothing touches an actor or the gate manager until `mp_world_ready()` (mp.c: a save
applied and its first arrival finished). Before that `monsters_tick` only installs the gate tick
(when `g_currentMapTask` and the gate manager exist, every hop NULL-checked) and forgets its state
once. The hit callback and the target hook also return early without a world.
`g_playerActor` (+0xE15078) is an inline `Actor_t*[3]`, read as `((Actor_t **)RF4(rva))[i]`.
(Fixed 2026-10-20: an earlier build read it as a pointer to an array, which faulted on the title
screen where slot 0 is NULL.)

Because the spawn request is consumed during the arrival, before the world is ready, a PC that
then becomes a mirror (OFF -> MIRROR) also removes its own gates and their monsters
(`kill_local_spawns`, only actors still in a gate-manager slot).

`compute_role()` each tick: OFF when the field is not ready (fade, arrival, title) or the room is a
procedural-dungeon floor (442..453); otherwise AUTHORITY when `mp_map_authority()`, else MIRROR.
A change is applied at once during the first 20 field-ok ticks on a room (the settle window), later
only after it held for 30 ticks.

**Spawner suppression (no exe patch):** `monsters_tick` swaps the `gate_mng` task's +0x38 from
`Encounter_TickMonsterSpawnSlots` to `gate_tick` whenever it sees the original. `gate_tick` withholds
the map-load request (+98 → saved in `s_stashSel`, written 0) unless this PC is the settled
authority, then always calls the original (so its reaper keeps running). Becoming the authority
writes the request back (gate cursor +96 reset to 0 when both gate slots are empty); the game then
spawns this PC's gates on the next tick. So a solo player's gates appear 20 ticks after arrival.

Transitions on the same room:

| From → to | What happens |
|---|---|
| authority → mirror (a lower index arrived) | this PC's tracked gates and monsters are destroyed silently (`Task_MarkForDestruction`, no fx, no loot); the room's request is kept; the new authority's stream is mirrored |
| mirror → authority (the authority left) | all mirrors removed silently; the request is released; **fresh gates spawn** (v1 does not adopt mirrors) |
| new stream source | all mirrors removed, the new authority's set is mirrored |

## 4. Authority PC

Every tick (after `puppet_tick`):

1. **Tracking** (`trk_update`): compares each slot with its tracked pointer (pointer equality only;
   an actor is dereferenced only while it is still in its slot). When a tracked actor's tick becomes
   `Actor_TickPendingDestroyCountdown` (+0xA1850) or `Monster_TickExpandThenFadeAwayDeath` (+0xA97C0),
   or its task is dying, or it leaves the slot: **KILL** if its last HP was ≤ 0, else **DESPAWN**
   (tamed, game-destroyed). Reliable. The killer = `actor +0x120` (last attacker, written by
   `Combat_ResolveHit`): slot 0 / a companion → me; a puppet → that player.
2. **States** every 2 ticks while `mp_map_others() > 0`: one unreliable `MK_STATES` with all tracked
   monsters (8 + 4 + 48·n bytes, at most 588 B, about 18 KB/s).
3. **Freeze exemption:** a tracked monster within ±200 × ±120 units of a puppet gets control 0x40,
   so `Actor_RecomputePerFrameVisibilityFlags` (+0x9FA70) does not freeze it (0x20000000) and
   `Actor_PreTickFrameCleanupAndDecay` (+0x9FC90) does not auto-destroy it (0x20000000 + timer +56 = 0
   + no 0x200) while it is far from this PC's camera. The skipped +56 decrement is done by
   `monsters.c`. The bit is removed when no puppet is near (unless the game had set it).
4. **Remote hits** (`MK_HIT`, queued, applied before the tick chain): pvp.c's victim-side method in
   reverse. An AttackInfo is rebuilt with owner = **the attacker's puppet**, the puppet is dressed
   (flags 8, crit, accessory bits, height 0) and restored from a snapshot afterwards, then
   `Combat_ResolveHit(fake, monster +0xE8)`. Defence, element, crit, status procs, stagger,
   knockback (away from the puppet), the damage number here, aggro broadcast: all the game's.
   The puppet stays in the monster's +0x120 (killer detection). A `MK_RESULT` (damage, killed) goes
   back. Waits up to 90 ticks for a missing puppet or a paused pool (menu open here).
5. **Puppets as targets:** both calls of `Monster_PickClosestVisibleTargetFromParty` in
   `Monster_TickValidateOrAcquireTarget` are redirected to `pick_target_hook`. It runs the original,
   then, for a tracked **wild** monster (ctx +0x28 bit 3: the party-scan branch), tests each puppet
   by the same notice law (sight `stats+220`, FOV `stats+222` around facing +0x9C, moving or within
   64 sub-units, `Monster_DistanceToTarget` +0x23AA70, `Math_Atan2_Q12` +0x1B1900; scene type rule
   copied) and returns the closest. Target validation does not require party membership, and a
   puppet is a full player actor (stats, inner), so the AI can chase and attack it.
6. **Monster hits on puppets:** each puppet gets a private 448-byte hurt volume (shape copied once
   from its body volume +0xE8; channel bit 1 = ch0, tests nothing, no handlers, positioned like the
   body) registered every tick. Only volumes that test ch0 meet it: monster AttackInfos and spells,
   player/companion/monster **bodies** (push). The pair callback (section 7) forwards it only when
   the attacker volume's handler is `Combat_ResolveHit` and its resolved owner is a tracked, living
   monster: one `MK_ATTACK` (the AttackInfo fields) to that player, hit-stop 5/5 on the monster,
   spark + flash + sound on the puppet; the game records the ring entry (one hit per window).
   Everything else touching it is rejected (nothing recorded).
7. **Pointer scrub:** a puppet body is freed in the same frame it is killed (no pending-destroy
   countdown). When a puppet disappears, every tracked monster's +0x120, +0x118, +0x108 and AI ctx
   target (+0x128 → +8, only when ctx +0 is the actor) that points at it is cleared.

## 5. Mirror PC

- **Spawn** on the first state of an (id, gen): `Actor_SpawnAtPos(g_gameMainTask, char, 0, x, y)`
  (the same router the gates use; no AI script task is created), `Actor_AdvanceLevelByDays` to the
  sent level, spawn puff (`Monster_PlaySpawnEntryFxAndSfx` +0x15C970) when the authority spawned it
  in the last 30 ticks. Mirrors with id 0..9 go into the local kill list (companions fight them;
  room-clear checks, alerts and homing see them).
- **Inert:** task +0x38 = an empty function (the game's default `Npc_FinalizeTeleportAndNotify` state
  and every other state is gone), +0x40 = render-sync only (`Actor_SyncSceneNodeTransformAndAnim`,
  no physics/status/hit registration), +0x50 = a wrapper that frees our entry then calls the original
  (fallback `Actor_DestroyAndFreeResources` +0x9EDC0), actor +0x48 = empty, control 0x40 (never
  frozen or auto-destroyed off-camera). Re-asserted every tick while alive. The pre-tick stays.
- **Stream:** an 8-entry ring per mirror, played 6 authority ticks behind the newest stamp (one
  clock per stream, drift-corrected as puppet.c). Position, height, facing interpolated; clip,
  flags, HP from the nearer sample; clip time interpolated within one clip. Animation exactly as
  puppet.c (load the new clip, apply, release the old; rate pre-subtracted; loop bit; 8 extra clip
  refs per mirror). HP and max HP are written into the stats (HP never below 1 here).
- **Body volume** registered every tick as a monster body (ch2), testing nothing, no handlers;
  skipped while hidden or untouchable on the authority.
- **Local hits** (pair callback): attack volume with handler `Combat_ResolveHit`, owner (projectile
  chain resolved) = slot 0 or a companion, base ≠ 0 → `MK_HIT` to the authority; hit-stop, spark,
  flash, sound locally; counted (the ring gives one hit per window, so combo chains continue). A
  mirror never takes local damage. Volumes owned by a mirror never hit anything locally.
- **Monster attacks** (`MK_ATTACK`): `Combat_ResolveHit(fake, slot 0 +0xE8)` with owner = the
  mirror (its own crit, knockback away from where the mirror stands here); the mirror's whole actor
  and stats are snapshotted and restored, slot 0's +0x120 restored. Waits up to 90 ticks.
- **KILL:** HP = 0, prev x/y = position (drop spot), then **`Actor_OnDefeatedCleanup` (+0xA8E00)**
  on the mirror: XP to the local party (it loops `g_playerActor[0..2]`, not the killer), the local
  drop roll at the mirror, Prince Points, the farm-monster XP share, death sound and fx, destroy.
  Without loot (killer-only rule, not the killer): death sound + the cleanup's fx triggers
  (`Action_TriggerAttacker(g_gameMainTask, 6 / 8, ...)`) + destroy. **DESPAWN:** destroyed silently.
- **Removed silently** when the room changes, the role changes, the stream source changes, or an id
  has not been streamed for 120 authority ticks.

## 6. Decisions

**Drops and XP (v1 default: everyone on the map).** `Actor_OnDefeatedCleanup` already gives kill XP
to **every party member**, whoever struck, and drops are ground items that exist only on the PC
that rolled them (items are never replicated). So each PC on the map runs the full cleanup for each
shared kill: every player gets the XP and rolls its own drops ("instanced loot", like a companion's
share). Nothing can be duplicated between players, and no hooks are needed. Cost: Prince Points are
earned per PC and the `prince_points` region sums them (2 players = 2× PP per kill), and a request
that counts kills counts on each PC.
**Option `monsters_set_loot_rule(1)` (killer only):** non-killers get only the death fx; the
authority zeroes `stats+444` (kill XP) and `stats+288..+303` (drop items) of a monster a remote
player killed before its cleanup runs. The authority still gets the PP for a remote kill.

**Taming (out of scope).** Brushing or giving an item to a mirror goes nowhere (its state tick is
empty; the item is spent locally). A monster tamed on the authority leaves the kill list with flag
0x200: the reaper drops it, the mirrors get DESPAWN.

**Bosses and story fights.** Not shared: each PC runs its own (boss arenas are scene events whose
actors are never in a gate list; boss-class flag 0x800 and event-defeat 0x10000 are filtered; maze
floors 442..453 are OFF). A roaming boss form that a field gate spawns is shared like any other
gate monster.

## 7. Changes needed elsewhere

**proto.h**
```c
#include "monsters.h"
#define PROTO 7
enum { ..., M_PVP_RESULT, M_MONSTER };   /* append; every monster message: MonMsgHdr + payload */
```
The structs stay in `monsters.h` (`MonMsgHdr` 8 B, `MonState` 48 B, `MonHit` 80 B, `MonEvent` 16 B,
`MonResult` 12 B). Message layouts: `MK_STATES` = hdr + u32 authority tick + count × `MonState`
(unreliable); `MK_EVENT` = hdr + `MonEvent`; `MK_HIT` (to = authority) / `MK_ATTACK` (to = victim) =
hdr + `MonHit`; `MK_RESULT` (to = attacker) = hdr + `MonResult` (all reliable).

**pvp.h / pvp.c** (no second patch: the existing pair-call patch gets a callback)
```c
/* pvp.h */
typedef int (__fastcall *PvpMonsterHitCb)(void *atk_vol, void *target_vol);  /* 0 not mine, 1 counted, 2 rejected */
void pvp_set_monster_hit_cb(PvpMonsterHitCb cb);

/* pvp.c */
static PvpMonsterHitCb s_monCb;
void pvp_set_monster_hit_cb(PvpMonsterHitCb cb) { s_monCb = cb; }
/* in pvp_pair_cb, after the CH_PVP block, before forwarding to a[+0x98]: */
if (s_monCb) { int r = s_monCb(a, b); if (r) return (int16_t)(r == 1 ? 0 : 1); }
```
Return value semantics are those of `Hit_InvokePairHandlersAndRecordRecentHitId` (+0x244010): 0 =
hit recorded in both rings and the attacker's "connected" bit, non-zero = flags restored, nothing
recorded.

**mp.c**
1. New functions (declared in `monsters.h`):
   - `int mp_player_index(void)` → `s_me` (0 on the host / local).
   - `int mp_map_others(void)` → number of other players whose newest player state is fresh
     (< 90 ticks), has `PST_IN_FIELD` and `st.map == g_currentRoomId`. Store `st.map`, `st.flags` and
     the receive tick per player in the `M_PLAYER` handler (guests learn the other guests' states
     through the host's existing relay).
   - `int mp_map_authority(void)` → 1 unless one of those players has a lower index than `s_me`.
     Returns 1 in mode=local (and when alone).
   - `void mp_monster_send(int reliable, const void *msg, int len)`: host → every synced guest on my
     room (as above); guest → `send_to(0, ...)`.
2. `handle_msg`: `case M_MONSTER:` if `len >= 8`: `from = host ? peer : msg[2]`; on the host
   set `msg[2] = peer` and forward the message (same reliability: `msg[1] == MK_STATES` →
   unreliable) to every other synced guest whose room equals the `room` field (u16 at byte 4); then
   `monsters_on_message(from, msg, len)`. `monsters.c` drops messages for other rooms or other
   addressees itself.
3. `mp_init`: `int pvpOk = pvp_install(); ... monsters_install(M_MONSTER, pvpOk);` after
   `puppet_install()`.
4. `session_frame`: `monsters_tick();` right after `pvp_frame();`.
5. `local_frame`: after the pvp block:
   `monsters_local_echo(getenv("RF4MP_MON_ECHO") != NULL, 48 << 12); monsters_tick();`
6. Every `puppet_world_unloading()` call: also `monsters_world_unloading();`.
7. Disconnect of player `i`: `monsters_forget_player(i);`.
8. Optional host option (e.g. `OPT_MONSTER_KILLER_LOOT`): `monsters_set_loot_rule(options_get(...))`
   in `apply_options`, distributed like the PvP bit.
9. Optional test switch: `RF4MP_MON_FORCE_MIRROR=1` makes `mp_map_authority()` return 0 while
   another player is on the map (host acts as a mirror for the bot test, section 9).

**build.bat:** add `src\monsters.c` to the DLL's source list.

## 8. Hooks and patches

| Site | RVA | Expected | Replacement | Why |
|---|---|---|---|---|
| target pick (target held, 64-frame re-acquire) | **+0x1CA6E7** | `E8` → +0x1C6A70 (`E8 84 C3 FF FF`) | `hook_call` → `pick_target_hook` | add puppets to a wild monster's candidates |
| target pick (no target) | **+0x1CA7E5** | `E8` → +0x1C6A70 (`E8 86 C2 FF FF`) | `hook_call` → `pick_target_hook` | same |
| `gate_mng` task tick pointer (data, per world) | task +0x38 == +0x1E6240 | runtime pointer swap → `gate_tick` | withhold the spawn request on non-authorities |
| pvp.c's pair-call patch | +0x2440BC (pvp.c) | unchanged | callback `mon_pair_cb` via `pvp_set_monster_hit_cb` | hits on mirrors and on puppet hurt volumes |

Runtime data writes: mirrors' task +0x38/+0x40/+0x50, actor +0x48, control 0x40, position/facing/
scale/anim/HP, body volume +0x8A..+0xB4; puppets' private hurt volumes (static buffers); tracked
monsters' control 0x40 (near puppets) and timer +56, pointer scrubs (+0x108/+0x118/+0x120/ctx+8),
kill-loot fields (killer-only rule); `gate_mng` +96/+98, kill-list slots and +97 (mirrors).

Called functions (first 10 bytes checked): `Encounter_TickMonsterSpawnSlots` +0x1E6240,
`Monster_PickClosestVisibleTargetFromParty` +0x1C6A70, `Actor_SpawnAtPos` +0x15A4E0,
`Actor_AdvanceLevelByDays` +0xB32D0, `Actor_SyncSceneNodeTransformAndAnim` +0xA0F60,
`Actor_ApplyAnimArchiveToWidget` +0x1B6390, `nsFileArchive_Load` +0x241A50 / `_Release` +0x241B80,
`Task_MarkForDestruction` +0xA17A0, `Actor_OnDefeatedCleanup` +0xA8E00,
`Actor_TickPendingDestroyCountdown` +0xA1850, `Monster_TickExpandThenFadeAwayDeath` +0xA97C0,
`Combat_ResolveHit` +0xA2A50, `HitTask_RegisterChildTaskInChannels` +0x243000,
`Action_TriggerAttacker` +0xB55B0, `DamageNumber_Spawn` +0xB57F0, `Player_CheckStatusFlag` +0xB24C0,
`Sfx_PlayAtWorldPos` +0xA4770, `Monster_DistanceToTarget` +0x23AA70, `Math_Atan2_Q12` +0x1B1900,
`Monster_PlaySpawnEntryFxAndSfx` +0x15C970, `Actor_DestroyAndFreeResources` +0x9EDC0.

Globals: `g_activeKillAggregateList` +0xE9ABE8, `g_playerActor` +0xE15078, `g_gameMainTask`
+0xE12878, `g_currentMapTask` +0xE15188, `g_currentScene` +0xE98FA8, `g_globalGameStateFlags`
+0xE94F6C, `g_currentRoomId` +0x9EC578, `g_hitTaskScratchState` +0xE9E778.

## 9. Testing with one game

### 9a. Full loop in one game: `mode=local` + `RF4MP_MON_ECHO=1` (needs mp.c change 5)

This PC is the authority and also mirrors its own stream, 48 units to the right; the echo puppet
(peer 1) plays the other player: hits on mirrors come back as hits from the echo puppet, and real
monsters that attack the echo puppet hit me through the mirror. Use a save copy, a field map with
gates (e.g. a dungeon floor), show players on.

1. Arrive: "role off -> authority", "spawn request N released" 20 ticks later, gates spawn.
2. Each real monster gets a twin 48 units right ("mirror id k gen g spawned"), walking and animating
   in step about 6 ticks late. **Check the animation first** (section 10.1).
3. Hit a mirror: spark on the mirror, then the real monster flinches/knocks back away from the echo
   puppet, "player 1 hit id k: applied, HP a -> b", a damage number over the mirror.
4. Let a real monster notice the echo puppet (walk the puppet into its sight): it chases and swings
   at the echo; "id k hit player 1", then "id k hit me: applied" and I take the hit and knockback
   from the mirror's position.
5. Kill a real monster: "KILL id k", the mirror dies here too (death fx), XP twice (expected in
   echo), drops at both. Kill via the mirror: same, with killer 1.
6. Leave and re-enter the map, open a menu during a fight (hits wait, then drop after 90 ticks).

### 9b. Bot guest as a mirror receiver (host is the authority)

`build/bot_guest.exe RF4S.exe <slot> 127.0.0.1 47774 <secs>` already echoes the host's player state
48 units left, so the host sees the bot's puppet on its map and `mp_map_others()` = 1. Extend the
bot (`case M_MONSTER:`):
- log each `MK_STATES` (count, id/gen/char/hp/anim) and every `MK_EVENT` / `MK_ATTACK`;
- after the first states, send `MK_HIT` (to 0, from = bot index, room from the states) for one id
  with `base_atk = 30`, `version = MON_VER`, `serial` incrementing, once a second; log `MK_RESULT`.

Expect on the host: that monster takes damage, turns to the bot's puppet (aggro, `pick_target_hook`),
attacks it; the bot logs `MK_ATTACK` lines; at 0 HP the bot logs `KILL` with killer = bot index.
This tests tracking, the stream, remote hits, puppet targeting, hurt volumes and kill events.

### 9c. Bot guest as a fake authority (host is the mirror)

With `RF4MP_MON_FORCE_MIRROR=1` on the host (mp.c change 9), the bot sends a synthetic stream every
2nd frame: one `MonState` (id 0, gen 1, char 48 Orc, level 5, x/y = the host's last position + 40
units, `anim` = 0 so no clip change, hp 100) moving in a circle. Expect: the host's own gates do not
spawn ("role ... mirror"), an Orc mirror appears and circles, hitting it makes the bot log `MK_HIT`
(bot answers `MK_RESULT` damage 10 → damage number on the host). Bot sends `MK_ATTACK` (id 0, base
20) → the host takes damage. Bot sends `MK_EVENT` KILL (killer = 0) → the Orc dies on the host with
XP and a drop roll. Stop the stream for 2 s, then send gen 2 → old mirror replaced.

## 10. Test first (uncertain)

1. **Monster animation fields.** Monster models are assumed to use the player's playback layout
   (model = actor +0x20, rate +384, time +392, loop bit 0x4, clip id +0x1D0). Verified for the
   player and for `Player_StartAnimSequence` (+0x9F680), which monsters share; not seen in a
   monster's model yet. If mirrors freeze or snap, read a real monster's model fields live.
2. **Mirror inertness.** No AI script task exists on a mirror, but anything that calls a kill-list
   monster's ctx (actor +0x128 = NULL) could crash. Alerts were checked (`Combat_BroadcastAlert*`
   only spawns a "magic" child task, kind 0xE). If something does, set `inKill` off (do not register
   mirrors in the kill list) and retest.
3. **Freeze/auto-destroy of far monsters** on the authority and the 0x40 exemption (section 4.3):
   walk the bot puppet / echo far from the host's camera and check the monsters there still move
   and are not destroyed.
4. **Defeat cleanup on a mirror** (`Actor_OnDefeatedCleanup` called directly with HP 0): XP, drops,
   the popup, and that the actor is destroyed. Gates (status without bit 4) go through the
   fallback destroy.
5. **Targeting a puppet:** scripts that index party arrays by the target's inner +8 slot could read
   a companion's data; watch for odd behaviour and crashes in long fights.
6. **The settle delay** (20 ticks) before a solo player's gates spawn, and the role debounce when
   two players enter a map at nearly the same time (one round of gates may be destroyed).
7. pvp.c's pair callback order: with PvP on, a puppet's body is in ch7 and its hurt volume in ch0;
   check that friendly fire and monster hits on the same puppet both work.

## 11. Not handled (v1)

- Monsters on the authority freeze while **the authority** has a menu open (the game pauses its
  task pool); everybody's shared monsters stop. Remote hits wait up to 90 ticks.
- No adoption: when the authority leaves, the next player's game spawns fresh gates.
- Remote companions are invisible to the authority, so monsters never attack them; mirror-PC
  companions' hits count (credited to their player).
- Players walk through mirrors (mirror bodies test nothing, so no push), and through puppets.
- Grab/throw attacks land as ordinary hits on the victim (no grab).
- Map-object spawners (sealed rooms that spawn until cleared), boss arenas, scripted spawns, the
  maze, barn and companion monsters stay per PC.
- Status effects on monsters (poison, sleep...) are not shown on mirrors (stats +172 is sent, not
  applied); species-specific post-tick visuals (auras, spike-armour flash) are absent on mirrors.
- Taming (section 6).
