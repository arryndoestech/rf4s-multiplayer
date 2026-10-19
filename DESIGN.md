# RF4S Online Multiplayer: Design

> **Purpose.** Architecture, milestones and the record of every RF4S.exe structure the mod touches.
> **Verified** Every RVA in the structures table was read from the RF4S.exe IDB, and every hook site's bytes were checked there.
> **Status.** 2026-10-20: design done; M0–M2 code written and builds; nothing tested in game yet.

## 1. Goal

Two players on two PCs, playing in one world over the internet. The host's save is the world.
The guest gets a real second player body: it can walk, fight, use tools and be targeted by monsters.

## 2. Architecture: deterministic input lockstep

Both PCs run the full game simulation. Each frame they exchange only controller input, and both apply
the same input to the same tick. The world never has to be serialised, because both copies compute
identical state from identical input.

Why lockstep rather than state replication:

- **The game runs one fixed tick per frame, with no variable dt in gameplay.** `Engine_TickFrame_WithPacing`
  (+0x89570) runs `Input_TickPadStickPointerAndMotion` then `Task_RunTickChain` once per call.
- **World state is scattered across heap objects.** That includes the farm task, the gate manager, NPC
  streaming and the barn. Replicating all of it would mean finding every system first.
- **The engine was built for this.** It still has a stripped co-op layer: flag bit 0x2 spawns a "net_key"
  task, and the player pre-tick reads an input source that was removed (the 0x1000 branch of
  `Player_PreTick_InputMirrorRunFlagAndPassives`).

Lockstep costs:

- **Input delay:** D frames, default 3 (50 ms). If the remote input for a tick hasn't arrived, the game stalls.
- **Every source of non-determinism must be removed.** See §5.
- **Desyncs must be caught early.** Both sides exchange a state hash every 60 ticks.

### Players and slots

| Player | Party slot | Body | Input source |
|---|---|---|---|
| Host (P0) | 0 (`g_playerActor[0]`) | the original player | written into the global pad block on **both** PCs |
| Guest (P1) | 1 (`g_playerActor[1]`) | second `Player_CreatePlayerActorTask` actor | swapped into the pad block around **its** pre-tick only |

The guest needs party slot 1 free, so only one companion can join while a guest is connected.

### Per-tick flow (both PCs)

1. The game calls `Input_TickPadStickPointerAndMotion(NULL)`. Our hook replaces the call at
   +0x89587 and lets the original poll the local pad.
2. We copy the local pad block (200 bytes, +0xE98D10..+0xE98DD8) as this PC's input for tick `T+D`,
   and send it with redundant copies of the previous frames.
3. We wait until both players' inputs for tick `T` are known.
4. We overwrite the global pad block with P0's input for `T`. Menus, the UI and the host body all read this.
5. We stash P1's input for `T`. The pre-tick wrapper for the slot-1 actor swaps it into the pad block,
   calls the real pre-tick (which copies it into that actor's ActorInner), then swaps P0's input back.
   Verified: the pad globals +0xE98D48..+0xE98D5B are read by **no other `Player_*` function**. Everything
   downstream reads the per-actor ActorInner copy.

### Camera (milestone M3)

The camera position is simulation state, not just a view. `Map_TickEntityArray`,
`Actor_RecomputePerFrameVisibilityFlags`, weather and several script ops read `state` (+0xE980C0)
+0x10/+0x14. So both PCs must run an identical **sim camera**. The plan:

- The sim camera follows the midpoint of P0 and P1. A leash keeps the two players within one screen
  of each other.
- Each PC applies a **render-only** offset toward its own player during the draw, then restores the camera.

Until M3, the guest sees the host-centred camera.

### Menus (milestone M4)

Menus read the global pad block, which holds P0's input. Planned rule: the player who opens a menu owns
it, and while it is open the global block gets the owner's input. The world clock already pauses in camp
menus. Both screens show the menu at first; showing it only on the owner's screen comes later.

## 3. Session flow

1. Both players install the mod and set `rf4mp.ini` (host: `mode=host`; guest: `mode=guest`, `host=<ip>`).
2. The guest connects. HELLO and WELCOME check the protocol version and the exe identity
   (PE timestamp and size).
3. **(M2, implemented)** Both sit on the title screen. The host presses **F9**. START carries the host's
   RNG state and a start delay. Both PCs apply it at the same session tick, and lockstep begins.
4. **(M4, planned)** Before START, the host sends the save slot file. The guest writes it into an MP
   storage folder (the storage-redirect technique). The session then begins with a forced load of that
   slot on both PCs, which is a stronger sync point than the title screen.
5. In the field, both PCs spawn the guest body on the same tick (§6).

The guest never writes saves (M4: hook `Trigger_SaveMenu`). The host saves normally.

## 4. Network protocol (UDP, default port 47774)

Every packet starts with `u32 magic 'RF4M'`, `u8 type`.

| Type | Direction | Body |
|---|---|---|
| HELLO 1 | guest→host | u32 proto, u32 exe_timestamp, u32 exe_size |
| WELCOME 2 | host→guest | u32 proto, u8 accepted |
| START 3 | host→guest | u64 rng_state, u32 start_delay_ticks |
| INPUT 4 | both | u32 first_tick, u8 count, count × 200-byte pad blocks, u32 ack_tick, u32 hash_tick, u64 hash |
| BYE 5 | both | — |

Each INPUT packet carries the last up-to-8 unacked frames, so one lost packet costs nothing. Internet
play needs the host's UDP port forwarded. A relay or hole punching is future work.

## 5. Determinism checklist

| Threat | Where | Fix | State |
|---|---|---|---|
| Boot RNG seeded from QPC | `g_mmixRandomState` +0xE980A8, store at +0x1B18E1 | host sends its value in START; both write it | M2 done |
| Async loader uses a 5%-of-frame QPC budget | `g_asyncLoaderUseTimeBudget` +0xE17632 | set to 0 on session start | M2 done |
| Menu timers use QPC "ticks elapsed" | `g_frameTickDeltaPtr` +0xE96028 [1], written by `Engine_TickFrameTimingInputAndMotion` +0x4C900 | patch that store to the constant 1 | M3 todo |
| Other RNGs | `g_calendarDailyRandomSeed` +0xE94F98, `g_dungeonGenRngState` +0xE95D58, `g_voiceVariantRng` +0xE94FC8 | covered by the save-file sync point (M4); hashed now | partial |
| Movie playback bypasses the tick | `Cutscene_PlayVideoById` +0x3C53C0 | stall the peer until both finish | M4 todo |
| MU widget menus read SDL key/mouse events directly | responder chain (unverified) | route through the pad block, or block local keyboard on the guest | M4 investigate |
| Steam callbacks | `Application_TickAndRender` | believed outside gameplay | unverified |
| Prism (x64 emulation) vs native float behaviour | — | caught by the hash | unverified |

## 6. Guest body

- **Spawn trigger.** Evaluated inside the lockstep tick, so both PCs agree. The trigger fires when the
  session is active, `g_playerActor[0]` exists, slot 1 is empty, there is no fade (state flags bit
  0x8000000 clear) and no scene (`g_currentScene` == NULL).
- **Spawn call.** `Player_CreatePlayerActorTask(g_gameMainTask)`. It puts the actor in the first free
  slot (slot 1) and records the slot index at ActorInner+8.
- **Placement.** Copy the host's x/y (Actor_t +0x58/+0x5C, Q12) plus a small offset.
- **Known gaps:**
  - It shares the host's inventory and equipment pointers (ActorInner +1656..1672).
  - Party code treats slot 1 as a companion (gauge, XP share, re-teleport).
  - About 347 functions read `g_playerActor` directly, so talking, warps and beds act for P0 only.
  - Map transitions re-stage companions (`Scene_StageNpcsAndCompanions`), and it is untested whether
    slot 1 survives one.

## 7. Milestones

| # | Goal | State |
|---|---|---|
| M0 | Proxy DLL loads, verifies the exe, hooks the tick, logs | code written |
| M1 | Guest body spawns and is driven by a separate input stream | code written |
| M2 | UDP lockstep: handshake, START, input exchange, stall, desync hash | code written |
| M3 | Determinism hardening (menu tick delta), midpoint sim camera + per-PC render view, leash | todo |
| M4 | Save sync and load-slot sync point, guest never saves, menu ownership, cutscene/movie handling | todo |
| M5 | Guest's own inventory and equipment, slot-0 assumptions (talk, warp, bed, death), guest companion | todo |
| M6 | Desync recovery (resync from the host save at the next map transition), relay or NAT punch, UI | todo |

## 8. Structures touched (RF4S.exe+RVA base pointers)

Read from the IDB, image base irrelevant. Offsets are in bytes from the structure start.

### Globals

| Name | RF4S.exe+RVA | Type | Used for |
|---|---|---|---|
| `g_playerActor[3]` | +0xE15078 | `Actor_t*[3]` | party slots: 0 = host, 1 = guest body (+0xE15080), 2 = companion (+0xE15088) |
| party ActorInner array | +0xE15090 | `ActorInner_t*[3]` | written by the player creator |
| `g_gameMainTask` | +0xE12878 | `Task_t*` | parent for the guest body |
| `g_currentTask` | +0xE159A0 | `Task_t*` | — (read only for diagnostics) |
| `g_currentMapTask` | +0xE15188 | `Task_t*` | field detection |
| `g_currentScene` | +0xE98FA8 | ptr | non-NULL during scenes or events, which blocks the spawn |
| `g_globalGameStateFlags` | +0xE94F6C | u32 | 0x8000000 fade, 0x2 remote-client (never set), 0x1000 co-op (**never set**, nulls `Player_GetActor`) |
| `g_mmixRandomState` | +0xE980A8 | u64 | gameplay LCG `s = s*0x5D588B656C078965 + 0x269EC3`; synced and hashed |
| `g_calendarDailyRandomSeed` | +0xE94F98 | u32 | hashed |
| `g_dungeonGenRngState` | +0xE95D58 | u32 | hashed |
| `g_asyncLoaderUseTimeBudget` | +0xE17632 | u8 | forced to 0 |
| `g_frameTickDeltaPtr` | +0xE96028 | ptr | M3 |
| `g_calendarTask` | +0xE96008 | `Task_t*` | calendar work buffer hashed (first 64 B) |
| `g_gameFlagsBuffer` | +0xE9E4B0 | ptr → 832 B bitset | hashed |
| gold and materials | +0xE94FA0..+0xE94FB0 | u32 × 5 | hashed |
| `state` (camera state) | +0xE980C0 | `CameraState_t` (368 B) | M3; +0x10/+0x14 camera x/y feed entity streaming |
| `g_currentPlayerTaskForCamera` | +0xE12D68 | `Task_t*` | M3 |
| `g_coopPlayerTaskArray[3]` | +0xE12D50 | `Task_t*[3]` | dormant, not used |
| `g_coopPlayerCount` | +0xE94F78 | u16 | dormant, not used |
| `g_renderFrameCounter` | +0xE70490 | u32 | logging |

### Pad input block +0xE98D10 .. +0xE98DD8 (200 bytes, copied whole)

| RVA | Name | Meaning |
|---|---|---|
| +0xE98D10 | `g_inputButtonsReleasedEdge` | released edge bits |
| +0xE98D14 | `g_inputButtonsPressedEdge` | pressed edge bits |
| +0xE98D18 | `g_inputButtonsHeld` | held bits (A/B 0x1/0x2, X 0x4, Y 0x8, L 0x40, R 0x80, ZL/ZR 0x100/0x200, +/- 0x400/0x800, d-pad 0x1000..0x8000) |
| +0xE98D1C..+0xE98D30 | stick L/R scaled and averaged | |
| +0xE98D34 | `g_inputActivePadCount` | |
| +0xE98D38 | `g_inputState_HighBits` | mirrored to ActorInner +0x20 |
| +0xE98D48 | `g_inputKeyBitsAtPlus6` | lo → ActorInner +0x0C (held); hi (+0xE98D4C) → ActorInner +0x10 (pressed) |
| +0xE98D50 | (dword) | → ActorInner +0x18 |
| +0xE98D54 | `g_inputAnalogBits` | → ActorInner +0x14 |
| +0xE98D58 | (2 × i16 stick) | → ActorInner +0x24 / +0x28 |
| +0xE98DC4 | `g_inputState_StickInput` | |
| (excluded) +0xE98DD8 | `g_motionSensorHandlePool` | handles, local only |

### Task_t (pool entries, work buffer at +176)

| Offset | Field |
|---|---|
| +0x20 | flags (0x100 kill, 0x200 suspended, 0x4000 done this tick) |
| +0x28 | `hook_input_tick` |
| +0x30 | `hook_pre_tick` (player: `Player_PreTick_InputMirrorRunFlagAndPassives` +0x165060), **replaced for slot ≥ 1** |
| +0x38 | `tick_callback` (rewritten every state change by `Player_ProcessInput`) |
| +0x40 | `hook_post_tick` (player: `Player_PostTick_StatusDamageAndFloatingWidget`) |
| +0x48 | `hook_late_tick` |
| +0x50 | destroy hook (player: `Player_DestroyPlayerActorTask` +0x164FE0) |
| +0xB0 | `work_buffer` (the Actor_t for actor tasks) |

### Actor_t (600-byte task work buffer)

| Offset | Field |
|---|---|
| +0x00 | `Task_t*` back pointer |
| +0x54 | room/map id |
| +0x58 / +0x5C | x / y (Q12) |
| +0x9C | facing |
| +0x130 | stats (`ActorStats_t*` / `PlayerStats_t*`; hp at +0) |
| +0x1A8 | `ActorInner_t*` (players only, 0x7D0 bytes) |

### ActorInner_t (player action state, 0x7D0 bytes)

| Offset | Field |
|---|---|
| +0x00 | owner `Actor_t*` |
| +0x08 | player slot index (0..2) |
| +0x0C / +0x10 | held / pressed buttons (copied from the pad block by the pre-tick) |
| +0x14 / +0x18 / +0x20 | analog bits, extra word, high bits |
| +0x24 / +0x28 | stick x / y |
| +1656..+1672 | inventory, backpack and rune pointers, copied from `g_itemDatabase` (+0xE6EED0) — shared with the host |

### Functions hooked or called

| Function | RF4S.exe+RVA | How |
|---|---|---|
| `Engine_TickFrame_WithPacing` | +0x89570 | the call at **+0x89587** (`E8 rel32` → `Input_TickPadStickPointerAndMotion` +0x1C1780) is redirected to our tick hook |
| `Player_PreTick_InputMirrorRunFlagAndPassives` | +0x165060 | wrapped per actor via Task_t +0x30 (data pointer, no code patch) |
| `Player_CreatePlayerActorTask(parent)` | +0x164980 | called once to spawn the guest body |
