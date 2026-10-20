# Story and event coordination (`src/events.c`)

Status 2026-10-20: written and compiled (`cl /W4`, no warnings), not run in game yet. Addresses
are RVAs from the RF4S.exe image base, read from the IDA database (read-only). The scene scanner
was checked offline against the shipped `rf3.mc` (section 3.3).

## 1. The problem

Every PC runs its own game. Scenes start locally: on entering a map, talking, walk-in boxes, the
clock, flags. A scene's gate (its flags) closes only when its flag writes reach the other PCs:
the 6-frame delta period plus latency, and usually not until the scene's end, minutes later.
Until then the same gate is open on every PC, so two players can both play a story scene and
both run its completion part (double items, double `op 536` starts, two festival contests).

Rule: **a story or one-shot scene runs on one PC at a time.** Before such a scene runs its first
statement, its PC must hold the scene's **event token** from the host. The host is the arbiter,
as for the container locks. If another player holds the token, the scene does not start this
time. It can trigger again later, and by then the flags have arrived and its own gate is closed.

## 2. The scene-start funnel

The scene VM is the `ScriptVMContext_t` at `g_currentSceneNpcAiState` (`+0xE3CB18`, field +8 of the
scene context block at `+0xE3CB10`). Every scene start writes its bank slot (`vm+0x20`) and pc
(`vm+0x3C`), clears the registers and frame base, and sets `vm->state` (`+0x70`) to 4. Then one of
two things follows:

1. **The kick-off.** `NpcAi_StepScriptActionStateMachine(vm, 0)` (`+0x23FAB0`) runs the first
   statements right away. There are 9 such E8 calls, one after each inline start (listed in 4.1).
   The ninth, at `+0x1F6186`, is inside `NpcAi_StartEventScriptAtPc` (`+0x1F60C0`, the common start
   helper) and runs only when its `step_now` argument is 1.
2. **No step yet.** `NpcAi_StartEventScriptAtPc(ctx, bank_slot, pc, step_now = 0)` leaves the VM in
   state 4. Its first statement then runs in the next `NpcAi_PerFrameTick` (`+0x1F0648`,
   delta 200). Callers that pass 0: thrown items (`+0x1F1C7F`, `+0x1F1F82`), quest progress,
   soil inspect, the fishing catch, eating, game events 26 and 27, the per-frame map-bank start
   (`+0x1F05F6`), and talking (`NpcAi_TickOne` `+0x1F6BE4`, where the resolver picks `step_now`).

The game events (`g_gameEventQueue` `+0xE3CCB0`, 32 × 8 B, popped by `NpcAi_TickOneActor`
`+0x1F3DA0` while the VM is idle, dispatched through `g_npcAiEventKindDispatchTable_34`
`+0x4DB680`) all end in one of these two paths. For example:

- kind 4 = `NpcAi_TickOne` (talking)
- kind 14 = `NpcAi_DispatchPendingEventOrFinalize` (walk-in boxes, the modkit's "play scene now")
- kind 20 = the town-event map scene
- kind 24 = type 6 MapEnterScene
- kind 25 = type 7 MapLeaveScene
- kind 28 = the follow-up after a fade (warp arrival)
- kind 31 = the story-chapter map scene

**How events.c sees every start before the scene's first statement runs:**

- The 9 kick-off call sites are redirected to `kick_hook`.
- All 28 E8 calls of `NpcAi_StartEventScriptAtPc` are redirected to `start_hook`. It calls the
  original and then gates the unstepped VM when `step_now` was 0. When `step_now` was 1, the
  kick-off at `+0x1F6186` already gated it.

**Three outcomes:**

| outcome | what events.c does |
|---|---|
| run | Nothing changes. |
| deny | Sets `vm+0x88` (`replay_cached`). `Script_VMStep` (`+0x23EF60`) then runs END (0xFFFF) as its first instruction. With frame base 0, END sets state 1, the native end of a scene. This is the same as a scene whose gate fails on its first line: the caller's "state is 1" branch finalizes. |
| park (guest waiting for the host) | Sets `vm->state` to 2 (waiting) and the countdown at `vm+0x78` to 0x7FFFFFF0. When the reply arrives, the countdown becomes 0, so the next per-frame step moves to state 4 and runs the scene. If the reply refuses, `replay_cached` is set first, so that step runs END. This is how the modkit's script debugger parks scenes, with a long wait. |

## 3. Event identity and classification

### 3.1 Identity

A scene is `(bank kind, bank index, pc)`:

- The bank slot is `vm->bank`, a `MycfBankSlot_t`: `+8` kind (0 global, 1 primary, 2 map/tail),
  `+0xC` bank index, `+0x10` buffer, `+0x18` size, `+0x1C` loaded. `MycfBankSlot_LoadBank`
  `+0x23F9C0` writes these.
- The scene id packs these as `kind<<28 | bank<<16 | pc` (`EV_SCENE_ID`).

The bank index is the one the game loads:

- the map id for kind 2
- for kind 1: the NPC char id, `REG_SUBEV_NOW`/`RSV` for town events, or 211 + chapter for story

### 3.2 Token keys and the rule

Rules are applied in order; the first match wins.

| scene | token key | if refused |
|---|---|---|
| primary bank 211..224 (story banks: types 69/70/71/72, chosen by `NpcAi_CheckSpecialEventCondition` `+0x1FEAB0`) | `EVK_STORY`, global | refuse |
| primary bank 48..210 (town-event and quest banks: every step, starter, map scene and reaction) | `EVK_SUBEV(bank)` | refuse |
| ... the same, and the pc is a type 62 SubEventMorningScene | same | **host only**: a guest never runs it |
| an NPC bank scene registered as type 50 (special thrown item, the engagement ring) | `EVK_STORY` | refuse |
| map bank, type 6 MapEnterScene or type 15 WarpArrivalScene | the scene id | **defer** (4.3) |
| map bank, type 3 region box, 17 monster defeated, 68 area cleared, or 2 with a key ≥ 1025 (boss defeat) | the scene id | refuse |
| any other primary or map scene whose reachable code has op 559 `StartFestivalContest` | `EVK_FESTIVAL` | refuse |
| ... op 536 `StartReservedSubEvent` / 549 `FinishCurrentSubEvent` | `EVK_SUBEV(REG_SUBEV_NOW or RSV)` | refuse |
| ... a reward op (423/424 `GivePlayerItem`, 457/459 reward popups, 460 `AddRewardItem`, 462 `GiveRewardItems`, 675 `ConvertMedalsToGold`) | the scene id | refuse |
| everything else: global bank, NPC talk, gifts, examine text, type 7 leave scenes, shops, beds, doors | not gated, no cost | - |

**Cost.** Ungated scenes cost one bank-range check. In NPC and map banks there is also one or two
type-list walks (`bank_has`, the same walk as `Npc_FindNextActionEntryOfType` `+0x23DE30`) and,
the first time a scene is seen, a flow-follow of its bytecode (`scan_scene`). The scan result is
cached per scene id: 512 slots, cleared on world reset.

**What a gated start costs:**

- On the host: nothing. Its table answers synchronously.
- On a guest: the scene is parked for one round trip.
- A grant is delayed by 10 frames only when another player released the same key in the last 120
  frames. This delay is what lets that player's deltas arrive first.
- A key this PC already holds is granted at once. This covers chained scenes of one story or one
  town event.

**The token's lifetime.** The token is held while the scene runs, and while `g_currentScene` is
up, which covers a festival contest the scene spawned. It is released 12 frames after both are
over (more than the 6-frame delta period, as in locks.c). A second scene of the same key that
starts in that window keeps the token.

### 3.3 Evidence: the shipped rf3.mc, offline

Inputs:

- The PC `rf3.mc` (the bundlePatch1 copy, 248 primary banks, 872 map banks, 1 global).
- The modkit's disassembler (`rf4s_modkit.script`, flow-follow from each registered entry).
- The same rule as events.c.

`scan_scene` was compiled into a harness from events.c itself and run over all 10,067 registered
primary and map scenes. Its op flags match the modkit's on every scene (0 differences).

Registered scenes per class. Each count is the number of scenes in the class whose reachable code
contains that op. `flag writes` means EVAL statements.

| class | scenes | reward ops | 536 | 549 | 559 | flag writes |
|---|---:|---:|---:|---:|---:|---:|
| not gated, global bank | 102 | 0 | 0 | 0 | 0 | 18 |
| not gated, primary (NPC talk, second banks) | 6464 | **0** | **0** | **0** | **0** | 2065 |
| not gated, map bank (examine, leave scenes, ...) | 904 | **0** | **0** | **0** | **0** | 505 |
| STORY (story banks) | 359 | 9 | 0 | 0 | 0 | 216 |
| STORY (ring, type 50) | 6 | 0 | 0 | 0 | 0 | 0 |
| SUBEV (town-event banks) | 1705 | 69 | 87 | 127 | 0 | 1151 |
| SUBEV, host only (type 62 morning) | 44 | 0 | 0 | 0 | 0 | 44 |
| map scene, defer (types 6/15) | 319 | 4 | 0 | 0 | 0 | 141 |
| map scene, refuse (types 3/17/68/2≥1025) | 155 | 0 | 0 | 0 | 0 | 117 |
| FESTIVAL (op 559 by scan) | 72 | 0 | 0 | 0 | 72 | 72 |
| SUBEV (op 536/549 by scan) | 4 | 4 | 4 | 0 | 0 | 4 |
| per scene (rewards by scan) | 35 | 35 | 0 | 0 | 0 | 34 |

Without the scan, the trigger-type rule alone missed these:

- Volkanon's FestivalTalkDuring scenes (primary 3, type 24) start the contests: 7 scenes with op 559.
- Event-actor scenes in map banks 4, 44 and 70 (type 2, keys below 1025) start contests (65 scenes
  with op 559), and in banks 4 and 44 they also start a town event (4 scenes with op 536).
- 39 talk, gift and examine scenes give items.

With the scan, **no ungated scene contains a reward, op 536, op 549 or op 559.** Ungated scenes do
still write flags, for example a talk that sets "talked about X". A duplicate of such a write is
harmless: flags are bit-merged and idempotent.

## 4. Hooks

Every hook is an E8 rel32 redirect through `hook_call`. That function refuses a site whose call
does not target the expected function.

### 4.1 Kick-off sites

At every one of these sites: E8 → `+0x23FAB0` `NpcAi_StepScriptActionStateMachine`. Each is
preceded by `mov qword [vm+70h], 4`, with `edx` = 0. Replaced by `kick_hook`.

| site | caller (game event) |
|---|---|
| `+0x1EEFAF` | `Npc_TickScriptActionDispatch`, type 7 leave scene (25) |
| `+0x1F211B` | `NpcAi_BeginScriptedEventFromRequestDescriptor` (1) |
| `+0x1F2DBB` | `Scene_TickDispatchType6NpcEvent`, type 6 (24) |
| `+0x1F32BD` | `NpcAi_OnPostCutsceneFade_DispatchFollowupEvent` (28) |
| `+0x1F372D` | `NpcAi_CheckAndDispatchStoryEventByChapter` (31) |
| `+0x1F3950` | `OnRevival_DispatchNpcReactionAndTeleportCompanions` (3) |
| `+0x1F512D` | `NpcAi_DispatchPendingEventOrFinalize` (14) |
| `+0x1F6186` | `NpcAi_StartEventScriptAtPc`, `step_now = 1` |
| `+0x1F7541` | `NpcAi_TriggerScriptedEventKind58_ForceVolkanonReact` (19) |

The other xrefs to `+0x23FAB0` are the per-frame step (`+0x1F0648`, delta 200, not hooked) and
`.pdata`.

### 4.2 Start sites

At every one of these sites: E8 → `+0x1F60C0` `NpcAi_StartEventScriptAtPc`. Replaced by
`start_hook`. These are all 28 code xrefs in the exe. The one data xref is `.pdata`.

`+0x1F05F6 +0x1F08E2 +0x1F1C7F +0x1F1F82 +0x1F23C0 +0x1F26CD +0x1F2873 +0x1F2927 +0x1F2A45
+0x1F2B16 +0x1F2BE8 +0x1F2ED2 +0x1F30B4 +0x1F33A4 +0x1F3417 +0x1F34D6 +0x1F3570 +0x1F37C6
+0x1F3B5D +0x1F3D53 +0x1F6BE4 +0x1F6CD7 +0x1F702E +0x1F7143 +0x1F7250 +0x1F735E +0x1F73DE +0x1F744F`

The install log says `events: scene kick-off hooks n/9` or `scene start hooks n/28` when a site
does not match.

### 4.3 Deferred map scenes

A refused type 6 or type 15 scene is the map's own setup: NPC placement, barriers, the scene of a
first visit. It must still run for this player. events.c remembers the scene and asks again every
60 frames, without parking anything. When the token is granted and this PC is still in the same
room, it restarts the scene the way a walk-in box does:

- the map bank is reloaded if it was swapped
- `g_scenePendingEventPc` (context +0x10) = pc
- context +0x78 |= 1
- game event 14 goes into the empty queue head

The kick-off at `+0x1F512D` then finds the token held. The scene's own gate decides whether
anything happens, because by then the flags have synced. The scene is dropped when the room
changes or after 60 s.

### 4.4 Data this file reads

| RVA | name | use |
|---|---|---|
| `+0xE3CB10` | `g_currentSceneContext` block | +0 SceneState, +8 VM, +0x10 pending pc, +0x74 control flags (0x300200 = nothing is popped), +0x78 aux flags |
| `+0xE3CCB0` | `g_gameEventQueue` | head kind 0 = empty |
| `+0xE98FA8` | `g_currentScene` | a scene object is up |
| `+0x9EC578` | `g_currentRoomId` | for deferred scenes |
| `+0x1D74B0` | `GameFlags_ReadField` | reads `REG_SUBEV_NOW` (bit 162) and `REG_SUBEV_RSV` (bit 153), both 9 bits |
| `+0x4BF20` | `Toast_SpawnInstantMessage` | fallback toast, the same call as locks.c |

## 5. Messages

These are defined in `events.h`, with numbers clear of proto.h (1..10) and locks.h (16..19). Move
them into proto.h if you prefer.

```c
enum { M_EVENT = 20, M_EVENTREPLY, M_EVENTNOTE };
typedef struct { uint8_t type, seq, op; uint32_t key, id; } MsgEvent;              /* guest -> host; op 1 acquire, 0 release */
typedef struct { uint8_t type, seq, granted, holder; uint32_t key; } MsgEventReply; /* host -> guest */
typedef struct { uint8_t type, op, player; uint32_t key, id; } MsgEventNote;       /* host -> others; op 1 busy, 0 free */
```

All three are reliable and ordered, sent with the existing `mp_lock_send`. A release travels on
the same channel as the deltas, after them, so the host has the holder's flag writes before it
frees the key.

**Notes.** When the host has seen a token held for 60 frames, it sends a BUSY note to every other
player. Each of them gets a toast, "Player N is in an event.". The host's own player gets the same
toast through its table. A FREE note is sent when that token is released. `events_busy_text()`
gives the same information to the overlay.

## 6. Edits for you

None of these files was touched by me. The edits for each:

**`mp.c`:**

1. `#include "events.h"`
2. In `handle_msg`, right after `if (locks_on_message(peer, msg, len)) return;`:
   `if (events_on_message(peer, msg, len)) return;`
3. Everywhere `locks_player_left(peer)` is called, also call `events_player_left(peer)`. These are
   the `M_LOADED` case and the `NET_EV_DISCONNECT` branch in `pump_network` (host, `i > 0`).
4. Everywhere `locks_reset()` is called, also call `events_reset()`:
   - `pump_network`, when `i == 0` disconnects (guest: the host left)
   - `session_frame`, the `!ready` branch
   - `local_frame`'s ready transition (add it there next to `ss_reset(); world_reset();`)
5. Next to `locks_tick();`, in both `session_frame` and `local_frame`: `events_tick();`. It must
   come after `pump_network` so that replies are seen the same frame.
6. In `mp_init`, after `locks_install();`: `events_install();`

**`build.bat`:** add `src\events.c` to the second `cl` line, the one with `src\locks.c`.

**`proto.h` (optional):** bump `PROTO` to 7, so that an old guest without events.c cannot join and
run scenes ungated.

**HUD:** nothing to do. `hud_toast` now exists (`extern "C"` in hud.cpp, commit dc791f8), and
the linker uses it. Without a definition, the `/alternatename` in events.c would bind `hud_toast`
to `events_toast_fallback`, which uses the game's instant message. I checked this by linking
events.obj without a definition. Set `RF4MP_EVENTTOAST=0` to silence the toasts.

**overlay (optional):** show `events_busy_text()` in the players panel.

## 7. Rewards: what is applied once now

| path | single application? |
|---|---|
| items given by a script (423/424/460/462, reward popups) | Yes. They go to the bag of the PC that runs the scene. Every scene with such an op is gated, so two PCs never both run it while its gate is open. |
| gold, materials, prince points, fodder (SUM regions) | Yes. The runner's delta is added once by the host. |
| flags (`game_flags` SS_BITS), request word | Idempotent. |
| town-event start/finish (536/549: em.bin INIT, `REG_SUBEV_*`, WAIT_DAY roll) | Yes. Every 536/549 scene holds `EVK_SUBEV(bank)`, including the 4 map-bank starters. |
| festival prizes, rankings (`REG_FES_*`), personal best | Yes. The contest start holds `EVK_FESTIVAL` until `g_currentScene` drops at the contest's teardown. |
| town-event morning scene (type 62) | Host only. |
| type 8 DailyMorningReset (global bank, every morning) | Runs on every PC. It only clears daily flags: idempotent. |

Residual races, none of which doubles anything:

- Two ungated scenes writing the same host-wins field at the same moment, for example a talk that
  raises friendship while the other player's gift raises it too. One increment is lost.
- A kill-count request advanced on both PCs (type 37 is global and ungated). Requests are host-wins,
  so the count can lag.

## 8. Festivals and town events that move NPCs

**What happens today (with events.c):**

- **The festival day itself.** At 06:00 `Day_OnAdvance_EventChecks` (`+0x1F0C00`) sets
  `REG_FESTA` / `REG_FES_STATUS` on the host. world.c keeps the guest's PC from running the world
  part of the day, and the guest refreshes its NPC schedules after the host's snapshot. So every PC
  gathers its NPCs at the festival from the same shared flags. The gathering already works.
- **The contest.** Op 559 spawns a `SceneEvent` task (`+0x1DC540`). It builds its crowd from the
  villagers on that PC only and drives `REG_FES_STATUS` 1 → 2 and `REG_FES_1ST/2ND/3RD`. These are
  shared flags, so the other players' NPCs switch to their "during" and then "after" lines while
  the contest runs elsewhere.
- **One contest per world.** With `EVK_FESTIVAL`, a second player who talks to the organizer during
  the contest is refused and gets a toast. Once status 2 has synced, the scripts themselves offer
  nothing more. So there is one contestant per festival in v1.
- **Town events.** All their scenes are gated per bank. NPC movement inside a scene (event actors,
  warps, party joins) happens only on the runner's PC. Schedule overrides from em.bin
  `EV_SUBEV_INIT` are flags, so the other PCs pick them up the next time they refresh or spawn NPCs
  (on a map change). During the event, the other player may meet a participant who is "in the
  event" on the runner's PC but standing at home on their own.
- **Game event 2** (a companion leaves the party, queued by the nightly pick for participants) runs
  on the host only, because only the host does the pick. A guest's companion who is a participant
  stays in the guest's party.
- **Game event 20** (the town-event map scene) runs wherever a player enters the keyed map. It is
  gated by `EVK_SUBEV(bank)`.

**Proposal for v1:** keep it as is. The host owns the day (pick, festival flags), every PC runs
the festival gathering from the shared flags, and contests and town-event scenes are one PC at a
time through the tokens.

**Next steps for v2:**

- The host sends the participant mask of a new pick (the request-word bit 0x8 recording), so that a
  guest dismisses its own participant companions (it queues game event 2 locally).
- Let other players watch a contest or event: mirror the runner's camera and actors (the puppet
  system), not the script.

## 9. Dropped sessions

- **The host side.** `events_player_left(peer)` frees every token that player held, and sends FREE
  notes for the ones that had been announced. It is called when the player disconnects or returns
  to the title (`M_LOADED`).
- **The guest side.** `events_reset` drops its tokens, any parked scene and any deferred scene. A
  parked scene with no reply runs after 180 frames ("fail open"): an unreachable host must not
  freeze the story.

## 10. Tests

### 10.1 What to test first

1. **Hooks install.** The log shows `events installed` and no `hooks n/9` or `n/28` line.
2. **Funnel coverage, no gating.** Run `RF4MP_EVENTTEST=trace=1` in mode=local, alone. Every scene
   start logs one line with `kick` or `start`, its id and its class. To cover both paths:
   - walk through doors (type 7 leave and type 6 enter)
   - talk to a villager (ungated)
   - examine a sign (ungated)
   - step into a walk-in box (`kick` via event 14)
   - catch a fish (`start`, global, ungated)

   Nothing should be refused while no `busy=` is set.
3. **Parking.** Use `trace=1,delay=20,busy=0x1` (a key nobody uses). Every gated start then waits
   20 frames before running: talk to an NPC during a town event, or enter a map with a type-6
   scene. Check that the scene plays normally afterwards and that nothing freezes.
4. **Refusing.** Use `busy=story` / `busy=subev` (section 10.2).
5. **Two PCs, one town event.** Both players walk into the starter map within a second: one plays
   it, the other gets the toast. Then the second player re-enters after the first finished: the
   scene does not replay, because the flags have synced. Check the bags: the items are given once.

### 10.2 Single-instance test recipe (mode=local)

`RF4MP_EVENTTEST` is read once at start. Its fields:

| field | meaning |
|---|---|
| `busy=story` | pretend player 3 holds `EVK_STORY` and `EVK_FESTIVAL` |
| `busy=subev` | ... every town-event key |
| `busy=scene` | ... every per-scene key (map scenes, reward scenes) |
| `busy=all` | ... all of the above |
| `busy=0xKEY` | ... exactly that key, e.g. `0x60000048` = town-event bank 72 |
| `frames=N` | player 3 lets go after N frames; 0 = never |
| `delay=N` | the host's own requests are answered N frames late, which exercises parking like a guest does |
| `trace=1` | log every scene start and its class |

The pretend holder is armed once the game flags exist (a world is loaded). It is re-armed after
each world reset. Like locks.c's knob, it works in mode=local (and on a host without guests).

Recipes:

1. **Town event refused.** Load a save with a reserved or running town event (docs/50 §11.3
   describes how to reserve one by save edit). Set
   `RF4MP_EVENTTEST="busy=subev,frames=1800,trace=1"` and walk into the starter map or talk to the
   starter NPC.

   Expected:
   - nothing plays
   - the log shows `town event bank N (...) refused: held by player 4`
   - the toast says "Player 4 is in an event."

   After 1800 frames (30 s), trigger it again: it plays.
2. **Story.** Use `busy=story,frames=900,trace=1` on a save just before a story map scene (type 69
   on entering a map): it is refused, and it plays after 15 s once you re-enter.
3. **Deferred map scene.** Use `busy=scene,frames=600,trace=1` and enter a map whose type-6 scene
   is visible, e.g. the Dragon Room (map bank 60). The log shows the refusal. About 10 s later
   (`frames` plus up to 60 frames), while you stay in the room, it logs
   `deferred scene ... restarted`, and the scene plays.
4. **Parking on the host.** Use `busy=0x1,delay=30,trace=1`. Every gated start waits half a second
   and then plays. With `busy=story,delay=30`, a story scene waits half a second and is then
   refused (park, then deny).
5. **Festival.** On a festival day, use `busy=story,frames=0`. Talking to Volkanon about entering
   the contest is refused, with a toast.

### 10.3 Things to watch

- **Whether a parked scene shows anything.** The caller's "scene started" path runs before the
  park, for example the scene controller set to state 2 when context +0x74 bit 0 is set. A refused
  scene that was parked may flash the letterbox or hide the HUD for the park's duration. If that
  shows, the fix is to park before the caller's post-start code. Instead of parking, keep the
  game event in the queue (re-push it) and refuse at once.
- **The interaction NPC after a refused talk.** The refused scene ends on its first instruction,
  like a talk whose gate fails. Check that the NPC is released and that the player can move.
- **`RF4MP_TRACE`-style log volume.** `trace=1` logs every scene start, including the ones that
  happen every frame on some maps (walk-in boxes that re-fire). Turn it off for play.

## 11. Open items

- **The quest (request) banks** inside 48..210 are gated per bank like town events. Which request
  kinds load a primary bank in that range was not traced.
- **Map-bank type 2 scenes with keys below 1025** (examine text, event actors) are ungated unless
  the scan finds an op in its list. A one-shot examine that sets a flag and gives nothing can play
  on two PCs. That is harmless (flags only).
- **Unscanned scenes.** Scenes reached only by a different kind of start than the 9 + 28 sites are
  not seen. None is known: every code xref to the two start functions is hooked. A scene that
  starts another scene through an op runs inside the same VM, so it shares the token.
- **Bank range constants.** 48..210 and 211..224 come from docs/18 (the bank index space) and the
  chapter table at `NpcAi_CheckSpecialEventCondition`. A mod that adds banks outside these ranges
  is classified by the scan only.
