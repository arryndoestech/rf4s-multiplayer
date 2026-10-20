# RF4S Online Multiplayer: Design

> **Purpose.** Architecture, milestones and the record of every RF4S.exe structure the mod touches.
> **Verified** Every RVA below was read from the RF4S.exe IDB, and every patch site's bytes are checked at runtime before the mod writes them.
> **Status.** 2026-10-20: two-instance loopback passes (replica from boot, no desyncs). Verified in single-instance `mode=local`: the camera (shared midpoint + leash + per-PC view with the HUD held in place), the guest's own equipment/bag/rune pages and record, and the sidecar v2 round trip. Two instances on this VM crash VMware's graphics driver. Not yet tested across two PCs.

## 1. Goal

Two players on two PCs share one world over the internet. The host's save is the world, and there is no dedicated server.
The guest gets a real second player body: it can walk, fight, use tools and be targeted by monsters.
The engine has 3 party slots, so the practical ceiling is 3 players (§9).

## 2. Architecture: host-authoritative state sync (rebuild in progress, branch `state-sync`)

The lockstep design (§2-old below) needs one shared simulation, so both players are always on the same
map and any menu pauses both games. The rebuild drops lockstep: **every PC runs its own game freely**,
and only the state that must agree is replicated.

### Principles

1. **You are slot 0 on your own PC.** Each player's own character is the game's normal player
   (`g_playerActor[0]`, the global item pages, the global 100-byte record). Menus, HUD, camera,
   dialogue, tools, fishing, KO and map exits then work natively and only on that PC. No pad swaps,
   page swaps or camera hacks.
2. **Maps are independent.** Each PC loads whatever map its player is on. When two players are on the
   same map, each PC shows the other as a **puppet**: a second player actor driven only by received
   position, facing and animation, with input, AI, collision triggers, pickups and damage disabled.
3. **The host owns the shared world.** Story and event flags, the calendar and clock, weather, gold,
   shared storage and the shipping bin, farm fields, NPC friendship and records, the barn, requests and
   orders are replicated as **memory-region deltas**:
   - every region in the catalogue (`state_regions.h`: base pointer RVA, offset, size, merge rule) is
     snapshotted every few ticks; bytes that changed since the last snapshot are local changes;
   - a guest sends its local changes to the host; the host applies them and sends its own changes plus
     the accepted guest changes to every guest (the host is the single ordering point, so >2 players
     work the same way);
   - received bytes are written into memory and into the snapshot, so they are never echoed back;
   - conflicts in one window: the host's value wins. Per-region merge rules cover the exceptions
     (bit fields OR-merged where clearing never happens, counters such as gold summed as deltas, the
     clock takes the later time).
4. **Per-player state is never replicated:** the record, skills, bag/equipment/rune pages, held item,
   outfit, position and map. The guest's copy lives on its own PC and is persisted on the host in the
   sidecar `rf4_sNN_mp.sav` (§6): the guest uploads its payload every 10 s and on change; the host
   writes the latest one when it saves.

### Session flow

1. **Join.** As today, the guest's storage is redirected and it receives the host's save folder at
   startup (XFER). The guest picks the host's slot on its own title screen.
2. **After the guest's load:** the host sends a full snapshot of every shared region (the live world
   may be ahead of the file on disk, so drop-in joins work), and the guest applies its own payload from
   the sidecar to slot 0 (a new guest keeps the host's character as its starting point, minus the bag).
3. **Play.** Each PC ticks freely. Every tick each PC sends its player state (map id, position, facing,
   motion id and frame, held item) unreliably; every 6 ticks the region deltas go out reliably.
4. **Time.** Each PC's clock runs while its own player is in the field. The shared time is the later of
   the reported times within a day, so a player in a menu never holds back the others, and the clock
   never runs backwards.
5. **Night.** Getting into bed asks "wait for the others?". The day ends when every player is in bed:
   all PCs run the day change, then the host sends a full region snapshot so any RNG difference in the
   day change converges to the host's result. Only the host saves (the guest's Save options are
   disabled; its payload goes into the sidecar).
6. **Events.** An event or cutscene plays only for the player who triggers it. Its flag changes reach
   everyone through the region sync. While a story event runs on one PC, story triggers on the others
   are held (v1: a "busy" bit in the player state).
7. **Monsters, NPC positions, drops and effects are local** to each PC (v1). NPC schedules follow the
   shared clock, so NPCs stand in the same places.

### Pieces

| File | Role |
|---|---|
| `net.c` | reliable ordered + unreliable channels over one UDP socket, fragmentation, acks, ping, up to 3 peers; game-independent, unit-tested |
| `state_regions.h`, `state_sync.c` | the shared-state catalogue (verified against the save serializer) and the snapshot/delta/apply engine |
| `puppet.c` | the remote player's actor: spawn/despawn on map match, apply received transforms and motions, inert to the world |
| `mp.c` | session: join, XFER, slot-0 payload apply/upload, player-state messages, time rule, sleep barrier, guest save block |

Removed with lockstep: the input exchange, tick barrier, determinism fences, movie sync, shared camera,
leash, per-PC view, guest menu swap, guest tool/talk/warp/KO patches and the guest record swap.
Kept: storage redirect + XFER, sidecar, frame limiter and Return-to-Title fix.

### Testing without two instances on this VM

- `net.c` and `state_sync.c`'s delta engine have host-only unit tests (two sockets / two buffers).
- `mode=local` loops the session back inside one game: the local player's state is echoed as a puppet
  with an offset, and region deltas go through the full encode → decode → apply path.
- Two-PC tests later.

## 2-old. Architecture being replaced: deterministic input lockstep, guest = replica from boot

Both PCs run the full game. Each frame they exchange only controller input, and both apply the same
input to the same tick, so both compute the same world. Nothing is serialised.

The guest's game is a **replica of the host's from its first frame**:

1. **Storage redirect.** The guest's `SHGetFolderPathA` import is hooked. On the first
   `CSIDL_APPDATA` query, the guest connects, receives the host's entire save folder (every
   `rf4_*.sav`), writes it to `<game>\rf4mp\guest\Rune Factory 4 Special\` and returns
   `<game>\rf4mp\guest`. `MageEngine_GetStoragePath` appends the product name, so the guest boots from
   exactly the host's files. The guest keeps its own `Settings.plist`, and its own saves are never read
   or written.
2. **First-frame rendezvous.** Both games block in their first frame until the other is there, set
   `g_mmixRandomState` to the host's seed and start the lockstep at tick 0.
3. From then on, the title screen, the menus, the load, the arrival and the field are the same
   simulation on both PCs. **Only the host navigates the title.** The guest's input drives its body only.

Earlier designs started the session at the save load. That failed: the title screen runs a random live
scene, and its state (actor positions, NPC records, RNG draws) leaks into the world after a load. A
replica from boot has no leftovers to reconcile.

Why lockstep rather than replicating state:

- **One fixed tick per frame, with no variable dt in gameplay.** `Engine_TickFrame_WithPacing` (+0x89570)
  runs `Input_TickPadStickPointerAndMotion` then `Task_RunTickChain` once per call.
- **World state is scattered across heap objects**, such as the farm task, the gate manager, NPC
  streaming and the barn.
- **The engine was built for it.** There is a stripped co-op layer: flag 0x2 spawns a "net_key" task, and
  the player pre-tick has a removed input source under flag 0x1000.

### Players and slots

| Player | Party slot | Body | Input source |
|---|---|---|---|
| Host (P0) | 0 | the original player | written into the global pad block on **both** PCs (menus, UI, host body) |
| Guest (P1) | first free of 1..2 | second `Player_CreatePlayerActorTask` actor | swapped into the pad block around **its** pre-tick only |

### Per-tick flow (both PCs)

1. The tick hook replaces the call at +0x89587. The original poll runs against this PC's own *shadow*
   copy of the pad block, so edge detection (pressed and released) stays local.
2. The local block (200 B, +0xE98D10..+0xE98DD8) becomes this PC's input for tick `T+D` (D = 3) and is
   sent with up to 6 redundant frames.
3. Wait until both inputs for `T` are known (§4 explains how stalls are handled).
4. Every 60 ticks, hash the state (RNG, seeds, gold, party transforms and HP, calendar, flags) and
   exchange the hash.
5. Write P0's block into the global pad block, and stash P1's block for the guest body's pre-tick wrapper.
6. Spawn the guest body if needed (§6), then run the tick.

### Camera (M3)

The camera position is simulation state. `Map_TickEntityArray`, `Actor_RecomputePerFrameVisibilityFlags`,
weather and several script ops read `state` (+0xE980C0) +0x10/+0x14, so both PCs run the same
**simulation camera**.

- **Shared midpoint camera (done).** `Camera_TickFrame` commits its follow focus (host + lead) through
  `Camera_CommitTargetAndClampToBounds(state, focus)` (call at +0x9D9E7). With a guest body in the
  field, the hook passes the midpoint of that focus and the guest instead. The game then clamps it to the
  map bounds (`state` +0xAC / +0xB8, valid when `state` +0 bit 0) and eases toward it as usual.
- **Leash (done).** Inside the lockstep tick, the guest is clamped to ±320 × ±160 world units of the host.
  With the camera at the midpoint, each player then stays at least 40 units inside the 400 × 240 view,
  and inside the actor culling window (`state.pos` ±200 × ±120, `Actor_RecomputePerFrameVisibilityFlags`
  +0x9FA80), outside which actors are hidden and frozen.
- **Per-PC view (done, `view_follow=1` by default).** Each PC draws its view centred on its own
  player, clamped to the map bounds and eased. It is render-only:
  1. Around `sub_4CD910` (call +0x24614B), the view matrices of `g_currentCameraSettings` (+0xE6E8E8)
     are built twice. The unshifted view and inverse view (cam +752..+847) are saved; then the eye
     (+468/+472) and look-at (`*(cam+1024)` +32/+36) are shifted, the matrices rebuilt, and eye/look-at
     restored.
  2. The HUD is drawn through the same camera. So around the frame's render pass (call +0x89732 →
     +0x3C27A0), every HUD sprite gets the same offset added to its draw position (sprite +80/+84, added
     to its vertices at draw time), and has it removed afterwards. A HUD sprite is `work+8` of a task
     below `g_fMenuTask` (+0xE94FD8), `g_minimapTask` (+0xE95C50) or `g_bottomHudTask` (+0xE12870). It
     is accepted only if it is a type-2 node in the shape draw list (`g_shapeDrawList_tail` +0xE98CD0,
     linked through +24), so nothing else is written (about 110 sprites per frame).
  3. Afterwards the unshifted matrices are put back, so the next tick sees nothing changed.
     World-anchored sprites (companion gauges, damage numbers) correctly move with the world.
  4. **Menus and dialogue are never drawn shifted.** The offset snaps to 0 while any of these hold:
     game-state flag 0x800 (bag/camp menu), the host's input-lock bits (ActorInner +0x758 & 0x40108:
     menus, talk, events), or a stopped clock (calendar work +60 = 0).

Verified in `mode=local`: host y 154 and guest y 354 gave a camera y of 254; the leash stopped the guest
exactly at the limit; with the view shift on (offset −80), the HP/RP panel, clock bar, buttons and minimap stayed in place
while the world moved, Forte's gauge stayed on Forte, and the bag menu opened unshifted.

### Menus (M4, todo)

Menus read the global pad block, which holds P0's input. The plan: whoever opens a menu owns it, and its
input feeds the global block while the menu is open.

## 3. Session flow

1. Both players install the mod and set `rf4mp.ini` (host: `mode=host`; guest: `mode=guest`,
   `host=<ip>`). Environment variables `RF4MP_<KEY>` override the ini.
2. The host starts the game. Its first frame waits; the window title says "waiting for player 2", and
   **F10** plays solo. `lobby_seconds` sets an optional timeout.
3. The guest starts the game. During startup it connects (HELLO/WELCOME check the protocol version and
   the exe identity), receives the host's save folder and redirects its storage.
4. Both reach their first frame, exchange READY and start at tick 0 with the host's seed.
5. **Shift+F10** ends a session. After that, both games continue solo from the shared state.

## 4. Network protocol (UDP, default port 47774, PROTO 2)

Every packet starts with `u32 magic 'RF4M'`, `u8 type`.

| Type | Direction | Body |
|---|---|---|
| HELLO 1 | guest→host | u32 proto, u32 exe_timestamp, u32 exe_size |
| WELCOME 2 | host→guest | u32 proto, u8 accepted, u64 seed, u32 input_delay |
| READY 3 | both | — (at the first frame) |
| INPUT 4 | both | u32 ack_tick, u32 hash_tick, u64 hash, u32 first_tick, u8 count, count × 200 B pad blocks |
| BYE 5 | both | — |
| XFER 6 | host→guest | u32 total, u32 offset, u16 len, data (1 KB chunks of the packed save folder) |
| XFERSTAT 7 | guest→host | u32 chunks held, u32 first missing chunk, u8 done |
| PING 8 | both | — (keep-alive, every 250 ms from a separate thread) |
| VIDEOEND 9 | both | u32 movie number (§5) |

- **Stalls.** A tick waits for the peer's input. Window drags, movies and loading all freeze the game
  thread, but the keep-alive thread keeps sending, so only 30 s of total silence ends the session.
  While waiting, the window stays responsive (`PeekMessage` with `PM_NOREMOVE`).
- **Internet play** needs the host's UDP port forwarded. A relay or hole punching is future work.

## 5. Determinism checklist

| Threat | Where | Fix | State |
|---|---|---|---|
| Boot RNG seeded from QPC | `g_mmixRandomState` +0xE980A8 | set to the host's seed at tick 0 on both | done |
| Title screen state differs per PC | random live background scene | replica from boot (§2) | done |
| Async loader QPC budget | `g_asyncLoaderUseTimeBudget` +0xE17632 | set to 0 at session start | done |
| Menu and fade timers use QPC "ticks elapsed" | `g_frameTickDeltaPtr` +0xE96028 [1], `Engine_TickFrameTimingInputAndMotion` +0x4C900 | NOP the `jz` at +0x4C9C4 so the delta is always 1 | done |
| Movies run a modal loop without ticks and end in real time | `Cutscene_PlayVideoById` +0x3C53C0 | both enter on the same tick. The movie loop's own poll (+0x3C5732) is hooked; when either side's movie ends, VIDEOEND makes the other skip it. In sessions every movie is skippable (`jz` at +0x3C5778 NOPed). | done |
| Rendering draws from the gameplay RNG | draw lists (+0x89697), Muteki render (+0x1AA42) | RNG saved and restored around both | done (never triggered in tests) |
| Save folder differs | storage | guest gets the host's files | done |
| MU widget menus read SDL keys directly | responder chain | not observed so far; menus mirrored correctly | watch |
| Steam callbacks | `Application_TickAndRender` | believed outside gameplay | unverified |
| Native x64 vs Prism float behaviour | — | caught by the hash | unverified (both test instances run under Prism) |

## 6. Guest body

- **World tracking.** A hook on every call into `rf3BackupLoadDataApply` (+0x83DB6 E8, +0x82478 E9 tail
  jump, +0x1549FE E8) sets "world loaded". **It must pass the return value through:** the load menu treats
  0 as a corrupt slot and calls `SaveSlot_Clear` on its `rf4_sys.sav` listing (a 2026-10-20 bug did
  exactly that). A thunk on the title boot task's init (the `lea rdx` at +0x829A1 →
  `Boot_TitleMode_FlagWorldResetPlayer` +0x82A10) clears the flag.
- **Spawn.** Inside the lockstep tick, after the post-load arrival (state flag 0x800000 goes 1→0, on the
  same tick on both), with no scene or fade and a free party slot (1 or 2), call
  `Player_CreatePlayerActorTask(g_gameMainTask)`. The body is placed beside the host (x + 0x8000, Q12).
- **Input.** The body's `Task_t+0x30` pre-tick pointer is replaced by a wrapper that swaps the guest's
  pad block in around the real `Player_PreTick_InputMirrorRunFlagAndPassives`.
- **Finding: the guest can trigger map exits.** Walking the guest body into a room exit warped the whole
  party, and the guest body survived the transition. Whether a guest may lead warps is a rule still to
  decide (M5).
- **The guest's own items (done).** The guest body's ActorInner +1656/+1664/+1672 point at its own
  equipment (0x280 B, 11 slots), bag (0xBB0 B, 60 slots) and rune (0x610 B, 30 slots) pages.
  - **Layout:** each page is cloned byte for byte from the host's page (header: +0 → slots, +8 slot
    count, +11 type, +16 table; 48-byte slots: 28-byte item, +28 flags, +32 → header), with the inner
    pointers re-pointed at the clone.
  - **Contents:** the item records come from the sidecar. A new guest gets a copy of the host's worn
    gear and an empty bag.
  - **Rebuild:** `Actor_ReapplyEquipmentAndRecomputeStats` (+0x16CF80) then rebuilds models,
    quick-slots and stats.
  - **What follows the guest:** stats, attacks, weapon models, spells, item use and pickups all go
    through the actor, so they now use the guest's items.
  - **Still the host's:** `TileObject_ApplyToolHit` (tool strength on rocks/stumps) and the fishing rod
    readers read `g_playerActor[0]`, as do menus and the HUD.
- **The guest's own record (done).** `Equipment_ApplyBonuses` (+0xAE150) copies the global 100-byte
  record `g_playerEquipmentBonus` (+0xE7294C: HP, RP, base stats, level, xp, flags) into an actor's
  stats+416. `Save_SerializePlayerEquipment` (+0xAE750) copies it back, for any player-type actor, and
  also when an actor is destroyed.
  - **The fix:** all 4 + 7 call sites are hooked. For the guest (or while it is being created), the
    global is swapped with the guest's own record around the call.
  - **What it fixes:** the guest starts from its own record, and destroying the guest body no longer
    writes the guest's HP/RP/level over the host's.
  - **Verified:** the host record hash stayed constant over the whole run.
- **Known gaps (M5):**
  - It shares the host's inventory and equipment (ActorInner +1656..1672).
  - Party code treats it as a companion.
  - About 347 functions read `g_playerActor[0]` directly, so talking, warps and beds act for P0 only.
  - Map transitions: re-staging of companions is untested.

### Guest persistence: per-slot sidecar file (decided 2026-10-20, option C)

The guest's own state lives in a sidecar next to the host's slot: `rf4_sNN_mp.sav` (for example
`rf4_s05_mp.sav`, Newlywed slots use their own NN). The game's save format stays untouched.

**Why it works without extra plumbing:**

- **Steam Cloud:** RF4S's cloud rule (Steam appinfo `ufs`) is root `WinAppDataRoaming`, path
  `Rune Factory 4 Special`, pattern `*.sav`, recursive, quota 10 MB, **at most 50 files**. So the
  sidecar syncs automatically. Sidecars exist only for slots played in sessions, which keeps the count
  low (19 `.sav` files today).
- **Save-folder transfer:** it already packs every `rf4_*.sav`, so the guest receives the sidecars
  with the saves.

**Lifecycle (both PCs, so the guest's copy stays identical):**

- **Load.** When a slot is applied (the save-apply hook), read `rf4_sNN_mp.sav` for that slot (from
  `g_sys_activeSlotByBank` +0xE704B4 and the bank bit in `g_saveConfigFlags` +0xE704B0). Apply each
  guest record to the guest body when it spawns. With no sidecar, the guest starts fresh.
- **Save.** When the game writes slot NN, write the sidecar for NN from the live guest state. The
  host's file is the one that persists; the guest's copy is discarded at the next join. A save into a
  different slot writes that slot's sidecar, so copies follow the game's own save-to-slot.
- **Not handled by the game:** its slot copy and delete never touch the sidecar. A stale sidecar for an
  empty slot is harmless, because it is only read when that slot is loaded.

**Format (little-endian, versioned):**

| Offset | Field |
|---|---|
| 0 | magic `RF4G`, u16 version, u16 record count |
| 8 | CRC-32 of everything after this field |
| 12 | records |

Each record is `{u64 guest_id, u32 size, payload}`:

- `guest_id` is generated once per guest PC and kept in `rf4mp.ini`, so a world can hold several
  guests (3-player later).
- The payload holds: player name, gender and appearance; the 100-byte player record (level, stats);
  40 skills `{level, xp}`; 11 equipment `Save_Item_t`; the backpack (only filled slots, as
  `{u8 index, Save_Item_t}`); spells; the held item; and room for more fields by version.

**Implemented (payload version 2, 3,312 B):** version 1's fields plus the equipment (11), bag (60)
  and rune (30) item records and the bag slot count. Version 1 (484 B) held: live stats (stats+0..+27), the 100-byte
progression record (stats+416..+515: level u16 at +440, xp u32 at +444), 40 skills `{u32 level, u32 xp}`
behind actor+0x138, the held item (actor+496, 28 B), outfit (actor+488), gender (actor+568 bit
0x8000000) and watering-can charges (ActorInner+1855).

- **Which file:** taken from the region argument of `rf3BackupLoadJustInit` (call +0x157FB5) and
  `rf3BackupContinueJustInit` (call +0x157F35). `g_sys_activeSlotByBank` is not written on Continue or on
  save, so it can't be trusted.
- **On load:** the record is read there and applied when the body spawns.
- **On save:** `rf3BackupSaveInit(task, region)` (call +0x157A70, once per slot save on the main thread;
  the slot body is built before it returns) writes the record for that region's file.
- **Who reads it:** both PCs (the guest reads its redirected copy). The record is keyed by the guest ID
  (generated once into `rf4mp.ini`, sent in HELLO).
- **Verified (`mode=local`, test trigger `RF4MP_LOCAL_SAVE_AT_TICK`):** the capture wrote a 508-byte
  file with a valid CRC. Patching its level to 50 brought the body back at level 50.
- **Verified (version 2):** a fresh guest got the host's weapon (item 362) and an empty bag. Writing an
  item into bag slot 0 of the saved file brought the guest back with it.
- **Not yet exercised:** the real save-menu path.

## 7. Quality-of-life fixes (`fixes.c`, every mode, also `mode=off`)

| Fix | Site | What |
|---|---|---|
| Frame limiter | `call [__imp__Thrd_yield]` at +0x1A7C0, inside the 16 ms spin loop of `MageApplication_RenderScreen` (+0x1A794, 94 bytes checked) | a cave: `SDL_Delay(1)` (thunk +0x3F9FD6) while more than 2 ms remain (`g_lastFrameTime` +0xDEF550 + 0.016 − now), then `_Thrd_yield` (+0x443150). Same 60 fps; measured 77% → about 30% of a core. |
| Return to Title crash | `call SaveLoadMenu_RefreshTitleLabelFont` at +0x157D84 in `rf3MenuSaveLoad_TickReturnToTitleFade` | NOP 5 bytes (docs/43 §10 "Fix A") |

## 8. Milestones

| # | Goal | State |
|---|---|---|
| M0 | Proxy DLL, exe check, tick hook, log | done |
| M1 | Guest body spawned and driven by its own input | done (spawn verified; driving not yet seen in game) |
| M2 | UDP lockstep, desync hash, stalls, keep-alive | done (loopback) |
| M2b | Replica from boot: storage redirect, save-folder transfer, first-frame start, movie sync | done (loopback) |
| M3 | Shared midpoint camera + leash; per-PC view | done (HUD held in place, menus unshifted) |
| M4 | Menu ownership; guest-only menus; verify save-menu behaviour in sessions | todo |
| M5 | Guest's own inventory, equipment and skills, persisted in the per-slot sidecar `rf4_sNN_mp.sav` (§6); slot-0 assumptions (talk, warp, bed, death) | own equipment/bag/rune pages + record + sidecar v2 done; guest menus, tool-hit/fishing readers, talk/warp/bed/death todo |
| M6 | Desync recovery, relay or NAT punch, 3-player support | todo |

## 9. More than 2 players

Lockstep scales to N inputs (the host would relay). The engine does not: `g_playerActor` has 3 slots, and
monster targeting, party loops and the camera scan exactly those. 3 players (host + 2 guests, no
companion) fits as is. 4–8 would need bodies outside the party array and patches to targeting, hit
detection and transitions.

## 9a. Testing

- **`mode=local`:** one game, no network. The guest body is driven by a synthetic pad block: the stick
  words +0xE98D58/+0xE98D5A (full deflection 145) from the numpad, or a fixed walk pattern with
  `RF4MP_LOCAL_WALK=1`. It covers spawn, leash, camera and sidecar.
- **Test hooks:** `RF4MP_VIEW=guest` renders the guest's view; `RF4MP_LOCAL_SAVE_AT_TICK=N` runs the
  save path's capture + store at tick N.
- **Two-instance loopback:** covers the lockstep and the network. On this VM it has crashed the VMware
  SVGA 3D driver (`vm3dmp.sys`), so prefer a second PC.
- **Always use a copy of the saves.** `storage=<folder>` / `RF4MP_STORAGE` points the game at a base
  folder that holds `Rune Factory 4 Special\`.

## 9b. Future: dedicated server (after everything runs)

Goal: a CLI server on a VPS, running 24/7, with time stopped while nobody is connected.

- **Headless host.** The server is still RF4S.exe plus the mod, in `mode=server` with no local player
  and drawing skipped. Rendering never touches the simulation (the RNG fence never triggered). The game
  probably still needs a GL context for asset loading: native on a Windows VPS, or Wine plus a virtual
  display and software GL on Linux. It needs a legitimately owned copy, and the game starts through the
  Steam API, so Steam runs logged in there (no bypass).
- **Late join.** A replica can only start from boot, so a join triggers a reload cycle: the server
  saves (slot, sys file, sidecar), restarts its game, and everyone boots together from that save. That
  costs 30-60 s for everyone per join. The alternatives are a complete reset of title-screen leftover
  state, or full state snapshots.
- **Slot 0.** The world owner (when connected) drives the protagonist; everyone else gets guest bodies.
- **Idle.** With no players connected the server doesn't tick, so the world is frozen.
- **N players.** The server relays all inputs (star). The 3 party slots cap it at 3 players unless
  bodies outside the party array are done (section 9). Sidecar records are keyed by guest ID, so any
  number of players can persist in one world.
- **Keep the door open now:** keep the protocol host-relayed, keep "hosting machine" separate from
  "slot-0 player", and keep guest identity = guest ID.

## 10. Structures touched (RF4S.exe+RVA base pointers)

All values were read from the IDB. Offsets are in bytes from the structure start.

### Globals

| Name | RF4S.exe+RVA | Type | Used for |
|---|---|---|---|
| `g_playerActor[3]` | +0xE15078 | `Actor_t*[3]` | party slots: 0 = host, 1/2 = guest body or companion |
| party ActorInner array | +0xE15090 | `ActorInner_t*[3]` | written by the player creator |
| `g_gameMainTask` | +0xE12878 | `Task_t*` | parent for the guest body |
| `g_currentMapTask` | +0xE15188 | `Task_t*` | field detection |
| `g_currentScene` | +0xE98FA8 | ptr | non-NULL in scenes or events, which blocks the spawn |
| `g_globalGameStateFlags` | +0xE94F6C | u32 | 0x8000000 fade, 0x800000 arriving (map load until placed), 0x1000 co-op (**never set**) |
| `g_mmixRandomState` | +0xE980A8 | u64 | gameplay LCG `s = s*0x5D588B656C078965 + 0x269EC3`; seeded at tick 0, hashed, fenced |
| `g_calendarDailyRandomSeed` | +0xE94F98 | u32 | hashed |
| `g_dungeonGenRngState` | +0xE95D58 | u32 | hashed |
| `g_asyncLoaderUseTimeBudget` | +0xE17632 | u8 | forced to 0 |
| `g_frameTickDeltaPtr` | +0xE96028 | ptr → {now, delta, count} | delta pinned to 1 (patch +0x4C9C4) |
| `g_calendarTask` | +0xE96008 | `Task_t*` | calendar work buffer, first 64 B hashed |
| `g_gameFlagsBuffer` | +0xE9E4B0 | ptr → 16-byte header (heap pointer at +8) + flag bits | bytes 16..831 hashed |
| gold and materials | +0xE94FA0..+0xE94FB0 | u32 × 5 | hashed |
| `state` (camera) | +0xE980C0 | `CameraState_t` (368 B) | M3; +0x10/+0x14 camera x/y feed entity streaming |
| `g_saveConfigFlags` | +0xE704B0 | u32 | bit 0x40 = save bank |
| `g_sys_activeSlotByBank` | +0xE704B4 | u16[2] | current slot per bank (20 = new game) |
| `g_saveSlotMetadata` | +0xE70990 | 164-byte rows [bank*20 + slot] | player and farm names (only copy on disk = rf4_sys.sav) |
| `g_slotSave_checksum` | +0xE728F8 | u32 CRC + 140196-byte slot body | — |
| `g_lastFrameTime` | +0xDEF550 | double | frame limiter |
| `g_playerEquipmentBonus` | +0xE7294C | 100-byte record | the host's saved progression record (save file 0x54); seeds new player bodies |
| `g_currentCameraSettings` | +0xE6E8E8 | 3D camera object | eye +468/+472/+476 (float), look-at `*(+1024)` +32.., matrices +752 view / +800 inverse / +848 projection |
| `g_shapeDrawList_tail` | +0xE98CD0 | shape (2D/effect) draw list | node +0 type (2 = sprite), +8 flags (bit 0 hidden), +24 → previous; sprite +80/+84/+88 draw position (float) |
| `g_fMenuTask` / `g_minimapTask` / `g_bottomHudTask` | +0xE94FD8 / +0xE95C50 / +0xE12870 | `Task_t*` | HUD roots (children's work+8 = sprite) |
| `g_renderFrameCounter` | +0xE70490 | u32 | logging |
| `g_coopPlayerTaskArray[3]`, `g_coopPlayerCount` | +0xE12D50, +0xE94F78 | — | dormant, not used |

### Pad input block +0xE98D10..+0xE98DD8 (200 bytes, copied whole)

| RVA | Name | Meaning |
|---|---|---|
| +0xE98D10.. | `g_inputButtonsReleasedEdge` .. | edge, held and stick words read by menus and UI |
| +0xE98D38 | `g_inputState_HighBits` | mirrored to ActorInner +0x20 |
| +0xE98D3C | — | `Input_GetButtonsReleasedEdge(0)[1]` (that function returns base + 40): the movie loop's skip test (bit 0x200) |
| +0xE98D48 | `g_inputKeyBitsAtPlus6` | lo → ActorInner +0x0C (held); hi +0xE98D4C → +0x10 (pressed; also read by `TitleMenu_Tick`) |
| +0xE98D50 / +0xE98D54 | dword / `g_inputAnalogBits` | → ActorInner +0x18 / +0x14 |
| +0xE98D58 | 2 × i16 stick | → ActorInner +0x24 / +0x28 |
| +0xE98DC4 | `g_inputState_StickInput` | read by `TitleMenu_Tick` |
| (excluded) +0xE98DD8 | `g_motionSensorHandlePool` | local handles |

### Task_t (work buffer at +0xB0)

| Offset | Field |
|---|---|
| +0x20 | flags (0x100 kill, 0x200 suspended, 0x4000 done this tick) |
| +0x28 | `hook_input_tick` |
| +0x30 | `hook_pre_tick` (player: `Player_PreTick_InputMirrorRunFlagAndPassives` +0x165060), **replaced for the guest body** |
| +0x38 | `tick_callback` (rewritten on every state change) |
| +0x40 | `hook_post_tick` |
| +0x48 | `hook_late_tick` |
| +0x50 | destroy hook (`Player_DestroyPlayerActorTask` +0x164FE0) |
| +0xB0 | `work_buffer` (the Actor_t) |

### Actor_t (600-byte task work buffer)

| Offset | Field |
|---|---|
| +0x00 | `Task_t*` |
| +0x54 | room/map id |
| +0x58 / +0x5C | x / y (Q12) |
| +0x9C | facing |
| +0x130 | stats (hp at +0; +416..+515 progression record: level u16 +440, xp u32 +444) |
| +0x138 | skills -> 40 × {u32 level, u32 xp} |
| +488 | outfit variant (u16) |
| +496 | held item (Save_Item_t, 28 B) |
| +568 | control flags (0x8000000 = Lest; 0x20000000 = outside the culling window) |
| +0x1A8 | `ActorInner_t*` (players only, 0x7D0 bytes) |

### ActorInner_t (0x7D0 bytes)

| Offset | Field |
|---|---|
| +0x00 | owner `Actor_t*` |
| +0x08 | party slot index |
| +0x0C / +0x10 | held / pressed (copied from the pad block by the pre-tick) |
| +0x14 / +0x18 / +0x20 | analog, extra, high bits |
| +0x24 / +0x28 | stick x / y |
| +1656..+1672 | inventory, backpack and rune pointers (shared with the host; the serializer reads `g_itemDatabase` directly) |
| +1855 | watering-can charges (u8) |
| +0x758 | action flags (0x40108 = input locked: menu, talk, event; 0x40000 set while the bag menu is open) |

### Title menu work (`TitleMenu_Tick` +0x13D800)

| Offset | Field |
|---|---|
| +884 / +888 | menu and submenu index |
| +908 | idle counter: fade at 4650, attract movie after 4680 frames |

### Code sites hooked or patched

| Site | RF4S.exe+RVA | How |
|---|---|---|
| frame input poll in `Engine_TickFrame_WithPacing` | +0x89587 (E8 → +0x1C1780) | tick hook |
| draw-list setup | +0x89697 (E8 → `Renderer_BeginFrameSetupDualScreenDrawLists` +0x246140) | RNG fence |
| Muteki screen render | +0x1AA42 (E8 → `MutekiApplication_RenderScreen` +0x3E54F0) | RNG fence |
| save apply | +0x83DB6 E8, +0x82478 E9, +0x1549FE E8 (→ `rf3BackupLoadDataApply` +0x7F770) | world-loaded flag; returns the original value |
| title boot task init | `lea rdx` at +0x829A1 (→ +0x82A10) | thunk clears world-loaded |
| movie loop input poll | +0x3C5732 (E8 → +0x1C1780) | movie sync |
| movie skippable branch | +0x3C5778 `74 16` → NOP | sessions only |
| frame tick delta branch | +0x4C9C4 `74 0C` → NOP | sessions only |
| `SHELL32!SHGetFolderPathA` | import table | storage redirect (guest) / `storage` override |
| frame limiter | +0x1A7C0 `FF 15` call → cave | every mode |
| Return to Title fix | +0x157D84 `E8 B7 D4 FF FF` → NOP | every mode |
| `Player_CreatePlayerActorTask(parent)` | +0x164980 | called to spawn the guest body |
| slot load | +0x157FB5 (E8 `rf3BackupLoadJustInit` +0x80AB0), +0x157F35 (E8 `rf3BackupContinueJustInit` +0x81010) | remember the file, read the sidecar |
| slot save | +0x157A70 (E8 `rf3BackupSaveInit` +0x80630) | write the sidecar |
| camera focus commit | +0x9D9E7 (E8 `Camera_CommitTargetAndClampToBounds` +0x1AF440) | midpoint focus |
| view build | +0x24614B (E8 `sub_4CD910` +0x1AD910) | per-PC view: unshifted + shifted matrices |
| render pass | +0x89732 (E8 +0x3C27A0) | HUD sprites held in place, matrices restored |
| player record | `Equipment_ApplyBonuses` +0xAE150 at +0x8402A/+0x888DA/+0xADEB7/+0x154C86; `Save_SerializePlayerEquipment` +0xAE750 at +0x7D945/+0x7DA49/+0x7DB3F/+0x9EDEC/+0xA17E0/+0x15B288 (E9)/+0x167D0D | guest record swap |
