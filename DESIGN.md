# RF4S Online Multiplayer: Design

> **Purpose.** Architecture, session flow, protocol, the shared-world catalogue, and the record of every RF4S.exe structure, function and patch site the mod touches (§15).
> **Verified** Every RVA was read from the RF4S.exe IDB (read-only); every patched site's bytes and every called function's first bytes are checked at runtime before the mod uses them. Protocol and session details were read from the code (`src/`) on 2026-10-20.
> **Status.** 2026-10-20: state-sync rebuild on branch `state-sync`. Verified in game: `mode=local` puppet and friendly fire on the echo, host + headless bot guest (join, full snapshot, deltas, puppets, options), the ImGui panel. Not yet run: two real games on two PCs, the nights handshake, container lock refusals, live world refresh (§12).

All addresses are `RF4S.exe+RVA`. "file +0xNNNN" is a field's offset in `rf4_sNN.sav`; the live save buffer `g_slotSave_checksum` (+0xE728F8) is file +0.

## 1. Goal

Up to 3 players on separate PCs share one world over the internet. The host's save is the world; there is no dedicated server (§14 is the future plan). Each player runs their own game: players can be on different maps, and menus, dialogue, the HUD and the camera are their own. Players on the same map see each other.

## 2. Architecture

**Host-authoritative state sync.** Every PC runs its own game freely. Only the state that must agree is replicated:

- **The shared world** (flags, clock, weather, gold, storage, farm, NPCs, barn, requests, records) as memory-region deltas (`state_sync.c` + the catalogue `state_regions.h`, §5). The host is the single ordering point.
- **Each player's position, animation and held models**, shown as a puppet on the PCs whose player is on the same map (§7).
- **Each guest's own character** (record, skills, items, optionally wallet), uploaded to the host, which keeps it in the per-slot sidecar `rf4_sNN_mp.sav` when it saves (§6).

**You are slot 0 on your own PC.** Each player's character is the game's normal player (`g_playerActor[0]`, the global item pages, the global 100-byte record). Menus, HUD, camera, dialogue, tools, fishing, KO and map exits then work natively on that PC, with no input, page or camera swaps.

**Why not lockstep.** The first design ran one deterministic simulation on both PCs (input lockstep, guest booted as a replica of the host). It worked over loopback, but one simulation means both players are always on the same map, and any menu or event on one PC pauses both games. State sync removes both limits.

### Who owns what

| Owner | What |
|---|---|
| Host | the final value of every shared region; host-only regions (weather, daily seed, gossip topic, today's request NPC); the container lock table and every thrown-in deposit; shipping-bin processing; the daily world work (crop growth, barn day, farm-monster field work, weather field effects, debris roll); the morning after a night; saving the world and every guest's sidecar record; the session options |
| Each PC | its own player on slot 0 and everything local to it: menus, HUD, camera, dialogue, the events and cutscenes it triggers, map loading, monsters, NPC positions and AI, drops, effects, companions, puppets of the others, the clock's seconds |
| Guest | its own character; the host persists it (the guest's own save writes only to its redirected copy, discarded at the next join) |

### Pieces

| File | Role |
|---|---|
| `proxy.c` | the proxy DLL (`emotedriver.dll`) that loads the mod |
| `mp.c` | session: config, hooks, join + storage redirect, payload apply/upload, sidecar glue, messages, clock rule, shipping gate, nights, options, local mode |
| `net.c` | game-independent UDP transport: reliable ordered + unreliable channels, fragmentation, up to 3 guests (§4) |
| `state_sync.c`, `state_regions.h` | snapshot/delta/apply engine and the shared-world catalogue (§5) |
| `world.c` | live refresh of map objects after synced writes, guest day-work gates, loaded actor records, town-event bit repair (§5) |
| `puppet.c` | the other players' bodies (§7) |
| `pvp.c` | friendly fire (§8) |
| `locks.c` | one player per shared box (§9) |
| `sleep.c` | shared nights: the bed waits for the others (§3) |
| `options.c`, `overlay.cpp` | session/per-PC options and the F9 ImGui panel (§10) |
| `sidecar.c` | the `rf4_sNN_mp.sav` container (§6) |
| `fixes.c` | quality-of-life patches, every mode (§11) |

## 3. Session flow

**Config.** `rf4mp.ini` next to RF4S.exe, section `[mp]`: `mode` (`off` / `host` / `guest` / `local`), `host`, `port` (default 47774), `storage` (optional base folder instead of `%APPDATA%`, for test copies), `sync_every` (frames between delta messages, default 6), `guest_id` (generated once, 64-bit hex). `RF4MP_<KEY>` environment variables override the ini. `[options]` holds the options (§10), `[fixes]` the fixes (§11). Logs: `rf4mp_host.log` / `rf4mp_guest.log` / `rf4mp_local.log` / `rf4mp_solo.log`.

### Join

1. **Host.** At its first frame it opens UDP `port` (`net_host`) and accepts guests at any time. `accept_guest` refuses a different `PROTO`, a different exe (PE `TimeDateStamp` and `SizeOfImage`), or a full session.
2. **Guest.** The `SHELL32!SHGetFolderPathA` import is hooked. On the first `CSIDL_APPDATA` query (inside `MageEngine_GetStoragePath`) the guest connects (120 s timeout), receives `M_SAVES` (every `rf4_*.sav` of the host, sidecars included; 5 min timeout), deletes the old `rf4_*.sav` in `<game>\rf4mp\guest\Rune Factory 4 Special\`, writes the host's files there, copies its own `Settings.plist` in, and returns `<game>\rf4mp\guest`. The game appends the product name, so the guest lists and loads exactly the host's files; its own saves are never touched. If joining fails, the guest plays solo with its own saves.
3. **Host on connect:** `ss_peer_join`, then `M_OPTIONS`, then `M_SAVES`.
4. The guest picks the host's slot on its own title screen.

### Load

1. The slot-load hooks (`rf3BackupLoadJustInit` / `rf3BackupContinueJustInit` call sites) record the slot file (region 21..40 → file 1..20; +20 in the Newlywed bank, `g_saveConfigFlags` bit 0x40) and, on a guest, read this PC's record from the sidecar.
2. The save-apply hooks set "world loaded" (they pass `rf3BackupLoadDataApply`'s return value through: the load menu treats 0 as a corrupt slot and runs `SaveSlot_Clear` on its `rf4_sys.sav` listing). A thunk on the title boot task's init clears it. "World ready" = loaded and the first arrival finished (`GSF_ARRIVING` 0x800000 went 1 → 0).
3. When the world becomes ready (or unready), every PC runs `ss_reset` + `world_reset`; a guest sends `M_LOADED{slotFile}` (−1 at the title). The host marks it unsynced, frees its locks, re-joins its snapshot and runs `host_check_sync`.
4. **Host check:** the guest must have loaded the slot file the host plays; otherwise the host sends `M_TEXT` "The host is playing another save file." and waits for the next `M_LOADED`. If it matches, `send_full`: first `M_PAYLOAD` with the newest copy of that guest's character the host holds in memory (if any), then `M_FULL{hasPayload, night}` + a full snapshot of every enabled region. The live world may be ahead of the file, so drop-in joins work.
5. **Guest on `M_FULL`:** puts its character on slot 0 (`guest_apply_self_now`: the host's in-memory copy, else the sidecar record, else "new"), applies the snapshot (`ss_apply_full`, the clock copied raw), runs `world_on_full_applied`, and is synced. A guest that is never synced applies its character anyway 300 frames after arriving.

### Play

Each frame, from the tick hook (before the game's tick): `pump_network`, `locks_tick`, `apply_options`, `world_tick`, `host_morning` (host), sync checks, then:

- **Player state every frame**, unreliable: `M_PLAYER` (flags, slot file, 64-byte `PuppetState`). Guest → host; the host sends its own to every synced guest and relays each guest's to the other synced guests.
- `puppet_tick`, then friendly fire (`pvp_tick`, outgoing hits and results).
- **Region deltas every `sync_every` frames** (6 = 100 ms), reliable, while the world is ready, someone is synced and no night is running: a guest sends `ss_collect`; the host sends `ss_collect_for_peer` to each synced guest. A guest whose engine reports `ss_need_full` (dropped data or a moved heap block) sends `M_LOADED` again and gets a fresh full snapshot.
- **Character upload:** a guest sends `M_PAYLOAD` every 600 frames (10 s) when its payload hash changed, and always when its save menu saves and on shutdown.
- **Shipping only on the host.** `ShippingBin_ProcessOvernight` is called at 8:00 from `Calendar_TimeAdvance` and from `Player_SleepInBed`. On a synced guest both calls return 0 and leave the bin alone; the host empties the bin and its gold and bin changes sync.
- **Saving.** The host's save (`rf3BackupSaveInit` call site) writes every known guest's latest payload into that slot's sidecar. A guest's save only uploads its character; its world file lands in its redirected copy.

### Clock

The clock region is minute..year (calendar work +4..+23, `SS_MAX_LEX`: the later time wins). Seconds stay local. Each PC's clock runs while its own game runs it. The write hook `clock_write_hook` decides how a received later time is applied:

- **Full snapshot:** copied raw.
- **Same day, same hour:** the minutes are copied.
- **Same day, later hour:** this PC's clock is set to minute 59 of its current hour, so the game rolls the hour itself and fires the per-hour callbacks (NPC schedules, flag clears, 6:00 day work, 8:00 shipping); the next delta catches up.
- **Another day, on a guest:** copied raw (its daily work is skipped anyway, §5).
- **Another day, on the host:** applied with `Calendar_SetAbsoluteDateTimeAndAdvance` (flag 0x10 keeps the previous time), so every crossed hour fires its callbacks, 6:00 included; `world.c` then sends the new day to everyone.

### Nights

`sleep.c` replaces slot 204 of `g_sceneActionHandlerTable` (`Bed_TickSleepSequence`, op 204 SleepInBed). Every bed ends in that op. A cinematic sleep (argument ≠ 0) that has not started (scene ctx byte 161 = 0) waits inside the bed scene while others share the world: the PC sets `PF_IN_BED` in its player state and asks `mp_all_in_bed()` every frame. Cancel (after letting go of it once) leaves the bed. Story sleeps (argument 0) are never held. Both calls of `Player_SleepInBed` are wrapped with `mp_night_begin` / `mp_night_end`.

1. **`mp_all_in_bed`.** Host: with "sleep together" on, every synced guest is in bed (`PF_IN_BED` or `PF_NIGHT`); with it off, at once. Guest: the host's `PF_NIGHT` is up.
2. **`mp_night_begin`** (only while others share the world). Host: `s_inNight`, `PF_NIGHT` up, and it records which guests were in bed; a host story sleep is a night like any other. Guest for which `mp_all_in_bed()` is false (a story sleep, or the host's night has not started): a **lone night** (below). Otherwise the guest sets `s_inNight` and `PF_NIGHT`.
3. While a night runs, deltas stop on every PC and received `M_DELTA` is dropped. A guest holds back an `M_FULL` that arrives before its own night has finished.
4. **`mp_night_end`.** Host: the morning is pending. Guest: its night is done; held messages are released.
5. **`host_morning`.** Once every guest that was in bed reports `PF_NIGHT` (or after 600 frames), the host increments the night counter, clears its flags, `ss_rebaseline()`, and sends every synced guest a full snapshot. A full snapshot is absolute: it replaces whatever the guests' own nights computed, RNG differences included. The guest clears `PF_IN_BED | PF_NIGHT` when it applies it.

**Lone guest night** (a story sleep only the guest takes): the night runs locally, then the guest drops its sync and sends `M_LOADED`; the host's world comes back as a full snapshot.

**Day change during play** (staying up past 6:00, a scripted skip, a guest's later day reaching the host): `world.c` notices the host's `Day_OnAdvance` from the play site and calls `mp_host_day_advanced()` 30 frames later. Unless a night or a morning is pending, the host rebaselines and sends every synced guest a full snapshot.

### Leave

- **Shift+F10** (any PC with the network up): `net_shutdown`, puppets dropped, peers cleared; the game continues solo from the current state.
- **Disconnect** (BYE or 30 s of silence): host: the guest's snapshot and locks are freed and its puppet removed; guest: when the host leaves, `locks_reset`, unsynced, solo. Saves stay on the host.
- Back at the title: `puppet_world_unloading`, `locks_reset`, `ss_reset`, `world_reset`, every peer unsynced.

### Local mode

`mode=local`: one game, no network. This PC's state comes back as puppet 1, 30 frames late and 32 units to the right (`puppet_local_echo`). Friendly-fire hits on the echo come back to this PC. Region deltas are collected every `sync_every` frames and only logged (with `RF4MP_TRACE`). Locks run with their test knobs (§9).

## 4. Network

### Transport (`net.c`, UDP, default port 47774)

One socket per context, owned by a background thread that receives, acks, resends, pings and times peers out, so a frozen game thread (window drag, loading) never drops the link. Peers: 0 = host, 1..3 = guests; a guest talks only to the host, which relays.

Datagram (little-endian, at most 1,200 bytes):

| Offset | Field |
|---|---|
| +0 | u32 magic `'RF4N'` |
| +4 | u8 transport proto (1) |
| +5 | u8 type |
| +6 | u16 arg |
| +8 | u32 token (random per connection, picked by the guest; other tokens are ignored) |
| +12 | body |

| Type | Direction | Body |
|---|---|---|
| CONNECT 1 | g→h | user blob (≤ 256 B), resent every 250 ms until answered |
| ACCEPT 2 | h→g | arg = the guest's peer id; reply blob (resent for a repeated CONNECT) |
| REJECT 3 | h→g | arg = 1 full / 2 refused by the accept callback; reply blob |
| UNREL 4 | both | one message (≤ 1,188 B); no ack; a backlog over 256 drops the oldest |
| REL 5 | both | u32 seq, u8 flags (1 first, 2 last fragment), u32 message length, fragment (≤ 1,179 B) |
| ACK 6 | both | u32 next expected seq, u8 bits[64] (bit i: seq next+1+i arrived) |
| PING 7 / PONG 8 | both | u64 sender clock (µs), every 250 ms; PONG echoes it (RTT) |
| BYE 9 | both | arg = reason; the host also sends it to unknown addresses |

Reliable channel: one fragment sequence per direction and peer, a window of 512 fragments (~600 KB), selective acks, resend after the RTO (RFC 6298 estimate, 300 ms initial, 40 ms..3 s, per-packet backoff) or once three later fragments are acked, AIMD congestion window (initial 32, minimum 16, slow start, halved once per RTT on loss). Reliable messages up to 64 MB, delivered once and in order. A peer silent for 30 s is dropped. Internet play needs the host's UDP port reachable (see Port forwarding); relay or hole punching is future work.

### Session messages (`proto.h`, `PROTO` 6)

The first byte of every message is its type. All little-endian, packed.

| Message | Direction | Channel | Body after the type byte |
|---|---|---|---|
| `JoinBlob` (CONNECT blob) | g→h | — | u32 proto, u32 exe_stamp, u32 exe_size, u64 guest_id |
| `JoinReply` (ACCEPT/REJECT blob) | h→g | — | u32 proto, u8 accepted, u8 you (peer id), char why[64] |
| `M_SAVES` 1 | h→g | rel | u32 count, count × {char name[48], u32 size}, then the files' data (≤ 16 MB) |
| `M_PLAYER` 2 | both (host relays) | unrel | u8 from, u8 flags (`PF_IN_WORLD` 1, `PF_IN_BED` 2, `PF_NIGHT` 4), i16 slot_file, `PuppetState` (64 B, §7) |
| `M_LOADED` 3 | g→h | rel | i16 slot_file (−1 = title); also "send me a full snapshot" |
| `M_DELTA` 4 | both | rel | a state-sync delta (§5) |
| `M_FULL` 5 | h→g | rel | u8 has_payload, u32 night, then a state-sync full snapshot |
| `M_PAYLOAD` 6 | both | rel | u64 guest_id, `GuestPayload` v3 (3,328 B, §6) |
| `M_TEXT` 7 | h→g | rel | text; the guest logs it and drops its sync |
| `M_OPTIONS` 8 | h→g | rel | u32 session option bits (bit = option id, §10) |
| `M_PVP_HIT` 9 | attacker→victim (via host) | rel | u8 from, u8 to, `PvpHit` (80 B, §8) |
| `M_PVP_RESULT` 10 | victim→attacker (via host) | rel | u8 from, u8 to, `PvpResult` (12 B) |
| `M_LOCK` 16 | g→h | rel | u8 seq, u8 op (0 release, 1 acquire all, 2 acquire any), u16 mask |
| `M_LOCKREPLY` 17 | h→g | rel | u8 seq, u16 mask, u16 granted (0 = refused) |
| `M_DEPOSIT` 18 | g→h | rel | u8 container (page index), u8 item[28] |
| `M_DEPOSITBACK` 19 | h→g | rel | same: the part that did not fit |

`M_LOCK`..`M_DEPOSITBACK` are defined in `locks.h`; the rest in `proto.h`. On the host, `from` is replaced by the actual sender before a relay.

### Port forwarding (`upnp.c`, host only, `[mp] upnp=1`)

After `net_host` succeeds the host calls `upnp_start(port, cfg.upnp, mp_log)`; it returns at once and a background thread asks the router, so the first frame never waits. The guest never maps anything (only the host receives unsolicited packets).

1. **UPnP IGD.** SSDP M-SEARCH from the default-route interface to 239.255.255.250:1900 (TTL 2, two rounds 800 ms apart, ≤ 2.5 s) for `InternetGatewayDevice:1/2`, `WANIPConnection:1/2`, `WANPPPConnection:1`. Each LOCATION's device description is fetched over plain HTTP/1.1 (connect 2 s, read 4 s, chunked bodies, stops at Content-Length). The first `WANIPConnection` / `WANPPPConnection` service whose `GetExternalIPAddress` returns an address is used. `AddPortMapping` UDP port→port to the LAN address of the interface that reaches the control URL, description "RF4S multiplayer", lease 3600 s renewed every 1800 s; on 725 (permanent leases only) lease 0; on 718 the entry is read back and accepted if it already points at this PC.
2. **NAT-PMP** (RFC 6886) when UPnP gives no mapping: UDP 5351 to the default gateway; external address, then a 3600 s mapping renewed at half its lifetime. The router may pick another external port; the join address uses it.
3. **Stop.** `mp_shutdown` → `upnp_stop`: signals the thread (≤ 2.5 s) and deletes the mapping from the calling thread; an interlocked state makes whichever side finishes last delete it. A mapping that could not be deleted expires with its lease.

The F9 panel shows `upnp_join_address` (the address to give guests), `upnp_status` (mapped / not available / failed with the router's reason, e.g. 606 = UPnP off, 718 = port taken by another device) and `upnp_hint` (what to forward by hand; for a private external address, i.e. carrier-grade or double NAT, it says forwarding on this router cannot help). `upnp=0` skips the router but keeps the join address and hint. `tests/upnp_probe.exe [port] [hold_s]` runs the sequence against the real router; `--selftest` runs the parsers and a fake IGD on 127.0.0.1 (44 checks). On this development VM (VMware NAT) no router answers: "not available", as expected.

## 5. Shared world

### Engine (`state_sync.c`)

Game-agnostic. A region is a run of bytes reached from the image base directly (deref 0), through one pointer (deref 1), or through a pointer array (deref 2: `*(*(base) + ptr_off + b*ptr_stride) + offset + e*stride`). The engine compares each region with a per-peer snapshot, encodes the changed runs (runs closer than 8 bytes are coalesced), and writes received runs into live memory and the snapshot, so nothing is echoed back. The host keeps one snapshot per guest ("what this guest is known to have"), so a change from guest A reaches guest B through the host's next collect for B.

**Wire format** (`SS_WIRE_VERSION` 1): u8 version, u8 kind (0 delta, 1 full), u32 ack (guest → host: host messages applied when it collected; lets the host detect crossing messages and echo its bytes so both sides converge), then runs until the end: u16 region index, varint logical offset, varint length, payload (delta `SS_BITS`: mask bytes then value bytes; delta `SS_SUM`: per-element signed deltas; everything else and every full-snapshot run: the values).

**Merge rules:** **HW** `SS_HOST_WINS` per byte (a guest change is accepted unless the host or another guest changed that byte since the guest last saw it). **BITS** `SS_BITS`: three-way per bit, only the bits the sender changed apply, host wins a bit on conflict; handles clears, so used for every bitset. **SUM** `SS_SUM`: signed per-element delta (width 1/2/4); `SSF_CLAMP0` clamps at 0 on the host. **MAX** `SS_MAX`: element-wise unsigned max. **LEX** `SS_MAX_LEX`: a multi-word number, the later value wins whole. **HO** `SSF_HOST_ONLY`: guests never send it and their drift is reverted. **CUSTOM** `SSF_CUSTOM`: writes go through the write hook (`clock_write_hook`, then `world_write_hook`).

**Heap regions** (game flags, clock, weather, item pages, farm tiles/soil/objects, search spots, villager records, barn names/fodder) are re-resolved on every collect; a NULL base is skipped. A changed block pointer counts as a re-created object: a guest re-baselines that block and asks for a full snapshot.

### Catalogue (`state_regions.h`: 61 regions, 137,133 bytes; full snapshot bound 140,439 bytes)

Built from the save serializer: `rf3BackupSaveDataBuild` (+0x7D6F0) reads every live source below; `rf3BackupLoadDataApply` (+0x7F770), `Save_DeserializeInventory` (+0x7F1E0) and `MonsterFarm_RestoreFromSaveData` (+0x1E2F10) write them back. Some fields are kept by the game in the save buffer itself ("in place": the live address is the save-buffer address; `rf3BackupContinueJustInit` +0x81010 restores them raw).

**Flags, clock, weather**

| Region | Location | Bytes | Rule | Notes |
|---|---|---|---|---|
| game_flags | `*(+0xE9E4B0) +16` | 832 | BITS | `g_gameFlagsBuffer` → `{u32 0x1000, u32 0xA00, ptr = block+16}` + FLG_/REG_ bits; allocated by `ScriptTask_FirstTimeInit` (+0x1EE440); file +0x1E8C4. `Calendar_TimeAdvance` clears ranges and REG_ fields are multi-bit, so not OR. NULLed by `Game_OnSceneUnload_TeardownNpcAiAndSceneState`; the alias `g_gameFlagsBuffer_dynamicHeader` (+0xE3CB60) is not cleared and not used. |
| clock | `*(*(+0xE96008) +0xB0) +4` | 20 | LEX, CUSTOM | `g_calendarTask` ("time_task", work 0x148 B, spawned at +0x82EBB): +4 minute, +8 hour, +12 day 1..30, +16 season 0..3, +20 year (+0 seconds Q12 stay local); file +0x08 |
| weather_pack | `*(+0xE96010) +0x38` | 4 | HW, HO | code/roll/pct/streak bits |
| weather_state | `*(+0xE96010) +0x40` | 20 | HW, HO | +0x44 roll, +0x48 pct, +0x4C streak, +0x50 runey countdown |
| weather_code | `*(+0xE96010) +0x70` | 8 | HW, HO | code copy +0x70, code +0x74 |
| weather_storm / weather_heavy | `*(+0xE96010) +0x778` / `+0x781` | 4 / 1 | HW, HO | storm dword, heavy-storm byte |
| daily_seed | +0xE94F98 | 4 | HW, HO | `g_calendarDailyRandomSeed`, file +0x20698 |

**Wallet and storage**

| Region | Location | Bytes | Rule | Notes |
|---|---|---|---|---|
| gold | +0xE94FA0 | 4 | SUM u32, clamp 0 | file +0x4C; option "shared gold" (§10) |
| materials | +0xE94FA4 | 12 | SUM u32, clamp 0 | lumber, stone, compost (file +0x3C/+0x40/+0x44); option "shared materials". +0xE94FB0 has no reference. |
| fridge, storage_chest, bookshelf, weapon_rack, wardrobe, tool_box, shipping_bin, shop_box | `*(+0xE6EED0) + page off` → slots | 28 B × 2,775 slots | HW | the 28-byte item record of each 48-byte slot (page table below) |
| inventory_flags | +0xE94F76 | 2 | BITS | `g_playerInventoryFlags_word`, file +0x50 |

Item pages: `*g_itemDatabase` (+0xE6EED0) + page offset → a 24-byte `InventoryPageHeader_t` (+0 → slots = header+24, +8 u16 slot count, fixed at capacity by `ItemDatabase_AllocateAndInit` +0x3FBE0, so storage tiers are only the REG_STORAGE_*_LV flags), then 48-byte slots: +0..+27 `Save_Item_t`, +28 slot flags (container tag), +32 → page header (never synced).

| Page | Offset | Container | Slots | Class | File |
|---|---|---|---|---|---|
| 0 | +0x00 | equipment | 11 | per-player | +0x5AA4 |
| 1 | +0x08 | backpack | 60 | per-player | +0x5BD8 |
| 2 | +0x10 | rune/spell page | 30 | per-player | +0x6268 |
| 3 | +0x18 | fridge | 990 | shared | +0x62A4 |
| 4 | +0x20 | storage chest (all tiers) | 990 | shared | +0xCEEC |
| 5 | +0x28 | bookshelf | 90 | shared | +0x18850 |
| 6 | +0x30 | weapon rack | 120 | shared | +0x13B34 |
| 7 | +0x38 | wardrobe | 120 | shared | +0x14854 |
| 8 | +0x40 | farm tool box | 150 | shared | +0x15574 |
| 9 | +0x48 | shipping bin | 300 | shared | +0x165DC |
| 10 | +0x50 | shop box | 15 | shared | +0x186AC |

**Farm**

| Region | Location | Bytes | Rule | Notes |
|---|---|---|---|---|
| crop_tiles | `*(*(+0xE95D50) +72 + 8f) + 64t`, bytes +0..+11, f < 9, t < 76 | 8,208 | HW, CUSTOM | `g_currentMapTiles` = "ffarm" task work (`FarmFieldTask_Spawn` +0x184356, once per world); file +0x18EA4 |
| soil_records | `*(*(+0xE95D50) +144 + 8f)`, 18 × 16 B | 2,592 | HW | file +0x1AEB4 |
| field_objects | `*(*(+0xE95D50) +216)` | 1,024 | HW, CUSTOM | 512 u16 object records (file +0x1B8D4) |
| search_spots_today | `*(+0xE9C498)` | 220 | BITS | `g_gameGlobalsSlotTable.entries[1]`, file +0x1BCD4 |
| crop_best_quality | +0xE90F61 (in place) | 55 | MAX u8 | file +0x1E669 |

**NPCs and romance**

| Region | Location | Bytes | Rule | Notes |
|---|---|---|---|---|
| npc_6, npc_friendship, npc_26, npc_daily, npc_56, npc_outings, npc_220, npc_gift_bits, npc_cards | `*(*(+0xE9C490) + 8·id)`, id 1..23, `NpcFriendshipEntry_t` (272 B) | 23 × 39 | HW; BITS for +52, +249, +252 | fields +6 (2), +12..+19 (friendship u32, line cursor, +17, +18), +26 (2), +52 daily bits (talked, gift today, dating, date state), +56..+58, +214 outing counter, +220..+233, +249 first-gift bits, +252 cards. Serializer loop at +0x7E620. |
| npc_bonus | +0xE729B0 (in place) | 2,700 | HW, CUSTOM | 27 × 100-byte bonus records of NPCs whose actor is not loaded |
| npc_equipment | +0xE914FC (in place) | 6,804 | HW | 27 × 9 `Save_Item_t` |
| card_bits | +0xE94218 (in place) | 108 | BITS | children 24..26 direct; 1..23 mirror +252 on save |
| guest_roster | +0xE9E3B0 | 244 | HW | travellers/children char 24..47, file +0x1DF34 |
| gossip_topic | +0xE9B308 | 6 | HW, HO | `Day_UpdateNpcDailyFlags`, file +0x21AB4 |
| family_name | +0xE3CBB7 | 19 | HW | inside `g_currentSceneContext` (+0xE3CB10, 0x370 B), file +0x1E656 |

**Requests, town, festivals**

| Region | Location | Bytes | Rule | Notes |
|---|---|---|---|---|
| request_word | +0xE9AC50 | 2 | BITS | slot 0 of `g_npcDailyRequestArray`; bit 0x4 = a town event was started |
| requests | +0xE9AC52 | 1,330 | HW | the rest: request slots, reward popup, throw templates, sub-event words (file +0x1E028) |
| today_request_npc | +0xE98DE4 | 4 | HW, HO | `g_dailyRequest_todayActiveNpcId` |
| prince_points | +0xE9AC08 | 8 | SUM u32, clamp 0 | +0 points, +4 tourists |
| prince_state | +0xE9AC10 | 24 | HW | rank, daily counter, license bits |
| effect_bits | +0xE9AC28 | 16 | BITS | party-join bits, festival bitmap, effect-29 grants, festivals ordered |
| sakura_state | +0xE9ABF8 | 16 | HW | |
| script_dword | +0xE9AC40 | 4 | HW | |
| entity_registry | +0xE95D60 | 512 | HW, CUSTOM | 64 × 8 B furniture/tile-object registry, file +0x1E6A6 |
| tame_ring | +0xE956A0 | 6 | HW | recent taming items |

House, farm, barn and storage levels and fashion unlocks are game flags; the save's mirror bytes are derived on save and not synced.

**Barn**

| Region | Location | Bytes | Rule | Notes |
|---|---|---|---|---|
| monster_table | +0xE98FB0 | 7,200 | HW | `g_MonsterFarmTable`, 200 × 36 B |
| monster_bonus | +0xE7343C (in place) | 20,000 | HW, CUSTOM | 200 × 100 B |
| barn_names | `*(+0xE9ABE0) +0` | 251 | HW | `g_farmMonsterMng`: 10 × 25 names + active count +250 |
| fodder | `*(+0xE9ABE0) +252` | 2 | SUM u16, clamp 0 | file +0x48 |
| boss_defeats | +0xE92F94 (in place) | 54 | MAX u8 | |

**Records**

| Region | Location | Bytes | Rule | Notes |
|---|---|---|---|---|
| sale_craft_records | +0xE6F100 | 4,296 | HW | best sale prices + craft levels, file +0x20750 |
| item_discovered | +0xE94110 (in place) | 160 | BITS | |
| shipped_once | +0xE943B4 (in place) | 160 | BITS | |
| fish_dex | +0xE98F88 | 16 | BITS | reset on festival day |
| fish_biggest / fish_smallest | +0xE942AC / +0xE942F4 (in place) | 72 / 72 | MAX u16 / HW | |
| minimap_revealed | +0xE956B0 | 1,440 | BITS | shared because only the host's save persists it |

### Live refresh (`world.c`)

The write hook sees the old and new bytes of the `SSF_CUSTOM` regions, records what changed and lets the engine write; `world_tick` then does per changed element what the game's own code does after the same change.

- **crop_tiles** (up to 24 per frame, any field). Tile +24 soil pointer, +32 sprite, +40 archive id, +42..+46 flags/radius/stage/overlay, +47 field index, +56 hit link are runtime. Kind 0 → `FarmTile_DestroyAndClear`; else +47 = field, release the sprite if kind or place changed on the displayed field, `Crop_FinalizeTickResolve` (also for fields not on display), then on the displayed field `MapEntity_RecomputeTileLink` (with the fade-in, `sprite +964`) when sprite or hit link are missing, else `Crop_FinalizeWriteState`. Rocks, stumps, weeds, branches and ore are tile kinds 1..37 and take the same path.
- **Tilling race.** The call to `Map_ForceSpawnAtFirstFreeSlot` in `Tool_TillGroundAndSpawnSoilTile88` is hooked: a guest in a session fills from the last free tile (same ATTR 0x20 gate), so host and guest tilling at once do not pick the same tile.
- **field_objects.** 512 u16 records: bit 0 used, bits 1..10 room, bits 11..15 hits left; used with a value below 0x800 = destroyed today. Dynamic tiles at map work +224 (count +9, ≤ 32) point at their record through tile +16. For a changed record a live tile points at: destroyed → `FarmTile_DestroyAndClear`; fewer hits → lower tile +8; a room mismatch → detach (`+16 = NULL`, logged).
- **entity_registry.** `dword0 = item<<16 | 0x8000 active | room`, `dword1 = y<<16 | x`. The visual is a `"furniture"` actor (task name string +0x4E5528, child of `g_gameMainTask`, actor +560 slot, +8 item+2048, +88/+92 Q12 place) whose tick rewrites the record every frame. While the map is settled (no `GSF_ARRIVING`/`GSF_FADE`), per changed slot: skip the slot the local player carries; remove extra or stale visuals (dirt clouds + `Task_MarkForDestruction`); spawn one with `TileObject_SpawnFurnitureVisualTask` for an active record in this room (room = `g_currentRoomId`, or none while `g_inputSuppressedFlag` +0xE94FD3 or main-task work +8 bit 1 is set); move it when x/y differ.
- **npc_bonus / monster_bonus.** A loaded actor carries its record in stats+416 (`Equipment_ApplyBonuses` at spawn) and writes it back on despawn (`Save_SerializePlayerEquipment`, called by `Task_MarkForDestruction`, saves and `Sleep_RestPlayerAndVillagers`), which would clobber a newer synced record. So when a record changes and its actor is loaded here, it is pushed into the actor: stats+416..+515 = record, stats+0 = HP, stats+8 = record+4, stats+4 = RP << 12. Villager id 1..26: `*(*(+0xE9C490) + 8·id) +64`; monster slot: the 11 actors at `*(+0xE9ABE0) +256+8j → +0` and party actors 1..2 with `+486 == slot`.
- **Town-event bit.** Invariant: request word bit 0x4 ⇔ `REG_SUBEV_NOW` (game-flags bit 162, width 9) ≠ 0 (set by op 536, cleared by op 549). On the host, after a session was seen, every 30 frames with no local scene: if the invariant failed for 180 frames, set or clear 0x4 to match and log it. `request_word` being BITS already avoids most losses.

### Day processing

| Path | What runs |
|---|---|
| `Calendar_TimeAdvance` (+0x85630, bottom-HUD tick), call +0x85815 | `Day_OnAdvance` (+0x85A60) when hour ≥ 6 on a new day; also 8:00 shipping (call +0x85710), 10/18:00 flag clears |
| `Save_SnapshotCalendarAndFriendship` (in `Player_SleepInBed`), calls +0x85D54 / +0x85D6C | `Day_OnAdvance` in a bed night |
| `Calendar_FastForwardForSleep` (+0x19BCF0, the time task's tick) | per crossed hour the 8 callbacks at work +0x48; at 6:00 the 8 at work +0xC8 (`Crop_AdvanceAllTilesForSleep`, `Weather_DayRollAndPick`, `Calendar_OnDayBoundary_RefreshMonsterFarm`); hourly `Weather_TimeAndWindTick`, `Map_RollAndRespawnDaily` |

`Day_OnAdvance` = `Sleep_RestPlayerAndVillagers`, search-spot clear, `MonsterFarm_DailyTick`, event checks, `Day_UpdateNpcDailyFlags`, `Day_RefreshNpcSchedules`, play time, flag range 752..969, `DailyRequest_PickTodayActiveNpc`, and clears main-task work +8 bit 1. There is no pass-out: staying up lets the clock pass 24:00 and 6:00.

**Rules (guest = a guest in a session):**

- Guest, all three `Day_OnAdvance` sites: only `Sleep_RestPlayerAndVillagers` and the bit-1 clear run; the day is pending until the host's full snapshot, after which `world_on_full_applied` runs `Day_RefreshNpcSchedules` (fallback: session end or 1,800 frames).
- Guest, calendar callbacks: the two indirect calls in `Calendar_FastForwardForSleep` go through a dispatcher that skips `Crop_AdvanceAllTilesForSleep`, `Calendar_OnDayBoundary_RefreshMonsterFarm` and `Map_RollAndRespawnDaily`.
- Guest, farm monsters: the single `TileObject_ApplyToolHit` call in `FarmMonster_TickFieldSweepToolUse` returns 0 (the monster still walks and animates; no tile, bin or gold changes).
- Guest, weather: both calls of `Weather_TickFieldEffects_RainWaterStormDebris` are skipped.
- Guest, shipping: skipped (§3).
- Host: everything runs; a play-site day change sends the day to everyone (§3).

### Not shared, and why

| What | Why |
|---|---|
| each player's record, skills, item pages, held item, outfit, gender, watering can, position | per-player; the guest's copy goes to the sidecar (§6) |
| clock seconds, calendar work +24.. (previous time, increment, flags, running byte +60, rolled mask +64) | per-PC; seconds would make the clock region change every frame |
| weather +0x3C accumulator, +0x62..+0x6F wind | advanced every tick from the gameplay RNG |
| villager +188/+192/+196 (room, x, y), +20, +48, +72..+88, +64 actor pointer | NPC positions are local; runtime state the loader resets |
| monsters, NPC AI, drops, effects, companions (`g_playerActor[1..2]`) | local to each PC; each PC runs its own party. Two players can recruit the same villager at once |
| live farm-monster positions (`Save_SerializeMonsterFarm` roster, file +0x1D9D0) | local |
| appearance change `g_playerAppearanceCharId` +0xE9AC38; difficulty/sound bits `g_globalGameStateFlags & 0x4000C780` | per-player |
| scene context (+0xE98F68, +0xE98F98/+0xE98FA0), flag mirrors in the save | ephemeral or derived |
| `rf4_sys.sav` (Rune Medals, achievements, slot names in `g_saveSlotMetadata` +0xE70990) | not part of the slot |

### Allocation (`world.c`)

Lists every PC fills "first free" collide when two PCs allocate in one sync window. **Crop tiles** (tilling at +0x189FEB, the host's daily debris at +0x186C7A, both → `Map_ForceSpawnAtFirstFreeSlot` +0x1878A0) and **furniture-registry slots** (`TileObject_AddToActiveTableAtTile` +0x191360 from the script op at +0x21AE07 and the wedding at +0x22913D) are host-arbitrated with `M_WALLOC` (24): a guest keeps a pool of entries the host reserved for it (up to 10 tiles of the field it stands on, 2 registry slots), renews them every 20 s, and takes the lowest pooled entry that is still free locally; the host grants from the high end, keeps the last 2 tiles of a field and the last 4 registry slots for itself, and skips reserved entries in its own allocations. A reservation ends when the host sees the entry filled, 10 s after the guest stops listing it, or after a 60 s lease; a leaving guest's reservations are freed. **Object records** (`Map_HandleSpecialTriggerEntity` +0x187A00 at +0x140017, +0x15250B `E9`, +0x21406E) start from a room-hashed index in a session, so the same room picks the same records and different rooms pick different ones. Verified with the bot: registry slots 63 and 62 granted, freed when it left.

**Per-PC bits in a shared region:** `ss_region_t` can mark bits as this PC's own (`ign_period`, `ign_off`, `ign_mask`): they read as 0 when collecting and are never overwritten when applying. `monster_table` uses it for +32 bit 0x80 of every 36-byte record ("an actor of it exists on this PC"), so a second player entering a barn sees the monsters there.

### Known conflict risks

1. **Two players in one box** would duplicate or lose items under HW; solved by the container locks (§9). Moving items between two different boxes is safe.
2. **Same-window field edits:** HW keeps the host's tile; the tilling hook avoids host/guest collisions, but two guests can still collide.
3. **field_objects allocation:** two PCs entering different maps can claim the same free record; the detach stops corruption, but that object stops being shared (needs per-room allocation).
4. **monster_table carries farm-work AI state** (+22 room code, +32 flags, work anchor) that the guest's roster still writes; may churn conflicts and reset the host's monster phase (watch `ss_get_stats()->conflicts`; fix: stop the guest roster or split those bytes off as host-only).
5. **Loaded actors:** a monster loaded on two PCs keeps its own HP/level on each until it despawns; the later write-back wins.
6. **Multi-bit REG_ fields** under BITS can merge two values into a third when written in the same window (rare: story fields are written by events on one PC).
7. **Unknown villager fields** (+6, +17, +18, +26, +56..+58, +220..+233): if one is per-frame runtime state it will churn HW traffic.
8. **Uncertain classes:** `family_name` (probably the child's name; its block is memset on scene unload), `tame_ring` (world or per-player?).
9. **`Calendar_SetAbsoluteDateTimeAndAdvance` sets calendar work +64 to 0xFFFF**; whether readers of +64 (`RuneMedal_PassiveTick` tests bit 2) do extra work is untested.
10. **Check, then take:** a quest script that counts items and then takes them with op 428 can lose the race between the two ops.

## 6. Players

**Own character on slot 0.** Each player is the normal player on their own PC. A guest's character comes from the host's in-memory copy, else its sidecar record, else it is new: a new guest keeps the host's character as its starting point, minus the bag, the runes, the held item, the carried item (equipment slot 0) and the spells (slots 7..10). `apply_self` writes the item records, bag slot count, the 100-byte record into `g_playerEquipmentBonus` (+0xE7294C), skills, held item, outfit, watering can and (v3, when not shared) the wallet, then runs `Actor_ReapplyEquipmentAndRecomputeStats` (+0x16CF80), restores the live HP/RP, and runs `Player_PostLoadRefreshEquippedSlots` (+0x16DB40) for the HUD. The gender is not changed (the world's player model stays; a mismatch is logged).

### Payload (`GuestPayload`, version 3, 3,328 bytes)

| Offset | Field | Source |
|---|---|---|
| 0 | u16 version (3), u16 bag slot count | bag page +8 |
| 4 | stats_live[28] | actor stats (+0x130) +0..+27 |
| 32 | record[100] | stats+416..+515 (level u16 +440, xp u32 +444) |
| 132 | skills[320] | `*(actor+0x138)`: 40 × {u32 level, u32 xp} |
| 452 | held[28] | actor +496 |
| 480 | u16 outfit | actor +488 |
| 482 | u8 is_frey | actor +568 bit 0x8000000 clear |
| 483 | u8 watering_can | ActorInner +1855 |
| 484 | equip[11][28] | page 0: 0 carried, 1 weapon/tool, 2 shield, 3 accessory, 4 body, 5 helm, 6 boots, 7..10 spells |
| 792 | bag[60][28] | page 1 |
| 2472 | rune[30][28] | page 2 |
| 3312 | u32 wallet[4] | gold, lumber, stone, compost (+0xE94FA0..); applied only for a resource that is not shared |

Version 2 is version 3 without the wallet (3,312 B); the sidecar reader accepts both, `M_PAYLOAD` only v3.

### Sidecar `rf4_sNN_mp.sav`

Next to the host's slot file (NN = file number 01..40; the Newlywed bank uses 21..40). The game's save format is untouched. Steam Cloud's rule for RF4S (`WinAppDataRoaming`, `Rune Factory 4 Special`, `*.sav`, recursive, 10 MB, at most 50 files) syncs it automatically, and `M_SAVES` carries it to guests.

| Offset | Field |
|---|---|
| 0 | magic `RF4G`, u16 version (1), u16 record count |
| 8 | u32 CRC-32 of every byte after this field |
| 12 | records: {u64 guest_id, u32 size, payload[size]} |

`sidecar_store` keeps every other guest's record and replaces the file atomically (`.tmp` + `MoveFileEx`). `guest_id` is generated once per PC into `rf4mp.ini` and sent in `JoinBlob`, so one world holds any number of guests. Which file: the region argument of `rf3BackupLoadJustInit` / `rf3BackupContinueJustInit` / `rf3BackupSaveInit` (21..40), plus the bank bit; `g_sys_activeSlotByBank` (+0xE704B4) is not written on Continue or save, so it is not used. The game's own slot copy and delete never touch the sidecar; a stale one is only read when that slot loads.

## 7. Puppets (`puppet.c`)

A puppet is a full player body (`Player_CreatePlayerActorTask` +0x164980: model 1217, clip set, stats, item pages, hit volumes, effect belts) that is **not in the party arrays** and does nothing by itself. Nothing is patched in the exe: all behaviour comes from the puppet task's own hook pointers. `puppet_install` checks the first bytes of every function it calls.

**Creation.** The creator takes the first NULL of `g_playerActor[0..2]` (+0xE15078) and, when all three are set, writes index 3 = `g_partyInner[0]` (+0xE15090, adjacent). So the code frees slot 2 when slots 1 and 2 are taken, calls it with `g_gameMainTask` (+0xE12878) as parent, and restores both arrays exactly. Monster targeting, camera, party HUD, save, sleep, companions and `Actor_DestroyAndFreeResources`' slot scan never see the body; up to 2 puppets plus 2 companions exist (the body table holds 8). The creator's `control_flags` 0x80/0x40 keep `Actor_RecomputePerFrameVisibilityFlags` from culling it.

**Inert hooks** (the scheduler calls +0x30/+0x38/+0x40 only while +0x38 is non-NULL; +0x50 on destroy):

| Hook | Player original | Puppet |
|---|---|---|
| task +0x30 pre-tick | `Player_PreTick_InputMirrorRunFlagAndPassives` (+0x165060): pad copy, RP, interact/tool volumes, facing-tile actions, trigger zones and exits | `Actor_PreTickFrameCleanupAndDecay` (+0x9FC90) only |
| task +0x38 tick | `Player_AnimEndTransition` → state machine | empty |
| task +0x40 post-tick | `Player_PostTick_StatusDamageAndFloatingWidget` (+0x165D10): motion, status damage, registration of body volumes +0xE8/+0xF0/+0xF8 | `Actor_SyncSceneNodeTransformAndAnim` (+0xA0F60) only, skipped while culled |
| task +0x50 destroy | `Player_DestroyPlayerActorTask` (+0x164FE0) | wrapper (below) |
| actor +0x48 `cb_anim_end` | `Player_AnimEndTransition` | empty |

Unregistered body volumes mean no push, no damage, no interact checks (`HitTask_Tick` only tests volumes registered this frame). ActorInner +0x758 gets 0x40108 (input locked) as a backstop. Footstep/clip sounds stay off (`actor+0x100` is armed only by `Player_StartAnimSequence`).

**Destroy wrapper.** The original zeroes `g_playerActor[inner+8]` (maybe a companion's slot by now), and `Actor_DestroyAndFreeResources` (+0x9EDC0) calls `Save_SerializePlayerEquipment` (+0xAE750), which would write the puppet's stats into the local record `g_playerEquipmentBonus`, and `Player_ClearEquippedToolSprites` (+0x1681A0), which marks the HUD's tool sprites (`g_fMenuTask` +0xE94FD8 work[185]/[186]). The wrapper snapshots both party arrays and the record, sets `g_fMenuTask` to NULL for the call, restores all of it, unlinks a carried item and releases the body's extra clip refs.

**Spawn and despawn.** Map = `g_currentRoomId` (+0x9EC578, u16 base room id, written only by `Game_BootMainWorld` and `Scene_FinalizeMajorTransition`; ids < 64 masked `& 0xFFFC`). Field ok = `g_playerActor[0]`, `g_currentMapTask` (+0xE15188), none of `g_globalGameStateFlags` (+0xE94F6C) 0x800000 / 0x400000 / 0x1000 / 0x8000000. A body spawns after 10 field-ok frames when the peer's newest state is under 90 frames old, has `PST_IN_FIELD` and the same room. It despawns (task flag 0x100) when the field is not ok (exit fade, arrival, sleep, title), the peer is on another room, or stale. It is hidden (node flag bit 0), not despawned, while a scene runs here (`g_currentScene` +0xE98FA8), while the sender's body is hidden, and while the sender rides (`PST_RIDING`: the mount is not replicated).

**Transform and animation.** Written every tick, final because the puppet runs no physics: x/y +0x58/+0x5C (Q12), height +0x50, depth +0x60, render offsets +0xCC/+0xD0, facing +0x9C, tilt +0xA2, scale +0x88. The current clip is the file index at actor +0x1D0 (model = actor +0x20: +8 flags with bit 2 loop, +384 rate float, +392 time float). On a new clip: `nsFileArchive_Load` (+0x241A50) the new one, `Actor_ApplyAnimArchiveToWidget` (+0x1B6390), then `nsFileArchive_Release` (+0x241B80) the old one. Every tick: rate, and time − rate so the post-tick's advance lands on the received time; the loop bit is copied. Each body keeps an extra ref on its last 16 clips. Gender/outfit/transform: the resolved model index (actor +0x1D8) and +0x220/+0x222/+0x22C/+0x1E8 are copied and the model re-attached with `Resource_AttachToTask` (+0x9F100) when it differs (`Player_SetCharacterVariantLestOrFrey` is not called: it changes shop and minimap icons).

**Held models.** Weapon, tool, shield, second dual blade and head accessory are MCModels owned by "equip" child tasks of the actor. When the received (weapon, shield, accessory) triple differs from the one built: kill the three equip tasks, clear stats +248/+256/+264, the signal slot (actor +0x250) +224/+232/+240 and stats +180/+182/+184, then `Actor_EquipStartingItemByNpcParam(body, id, 0, NULL, 0)` (+0xD4630) for weapon, shield (or just stored when bit 15 says dual blades suppress it) and accessory. Every tick bit 0x20000 of each equip task's work +32 mirrors `equip_hide`. `Player_OnEquipChanged` is not used (it would read the local player's pages and change the local HUD).

**Carried item.** When `carried` changes: kill the old item and spawn `Item_SpawnVisualTask(body task, record{id})` (+0xE9A20) as a child of the body's task, linked like the game's carry link (item +0x108 = carrier, node +136 = `CarriedItem_TickSpriteFollowCarrier` +0xEC520, node +144 = `Cloth_RenderSegmented` +0xEC8E0, node +152 = item, flags `& ~0x125 | 0x120`). Its hooks are replaced: tick = copy x, y, depth, room (+0x54), facing (+0x9E) and control flag 0x4 from the body; post-tick = transform sync only (no hit volume, no pickup); destroy = forget + original. `Item_SpawnVisualTask` marks ids 1025..1082 discovered in `g_itemDiscoveredBitset` (+0xE94110); that word is saved and restored around the call. Ids ≥ 0x454 have no icon and are not retried.

**Smoothing.** Per peer a 32-entry ring keyed by an unwrapped seq. A playback clock advances one sender tick per local tick, aims 4 ticks behind the newest state, corrects 5% of the error per tick, snaps past 30 ticks of error and never extrapolates. Position, height, depth and facing (shortest arc) are interpolated; jumps over 64 units snap. Discrete fields come from the nearer state.

### `PuppetState` (64 bytes, `PUPPET_STATE_VER` 2)

| Offset | Field | Source |
|---|---|---|
| 0 | u16 seq | capture counter |
| 2 | u16 map | `g_currentRoomId` |
| 4 | u8 flags | `PST_IN_FIELD` 1, `PST_HIDDEN` 2, `PST_LEST` 4, `PST_ANIM_LOOP` 8, `PST_BUSY` 0x10 (the sender runs a scene; not read by anyone yet), `PST_RIDING` 0x20 |
| 5 | u8 version | 2 (other versions are ignored) |
| 6 / 7 | i8 tile_x / tile_y | actor +0xCC / +0xD0 |
| 8 / 12 | i32 x / y | actor +0x58 / +0x5C |
| 16 / 20 | i32 z / depth | actor +0x50 / +0x60 |
| 24 / 26 | u16 facing / model_yaw | actor +0x9C / +0xA2 |
| 28 / 30 | u16 anim / action_state | actor +0x1D0 / +0x1CC |
| 32 | f32 anim_time | model +392 |
| 36 | i16 anim_rate_q8 | model +384 × 256 |
| 38..47 | u16 model_res, model_base, anim_base, outfit_base, outfit | actor +0x1D8, +0x220, +0x222, +0x22C, +0x1E8 |
| 48 | u16 scale | actor +0x88 |
| 50 | u16 carried | `actor+0x108` +380 & 0x7FF, when stats +178 ≠ 0, the entity is an item (+0x10 bit 0x10) and not riding |
| 52 / 54 / 56 | u16 weapon / shield / accessory | stats +180 / +182 (bit 15 = suppressed) / +184 |
| 58 | u8 equip_hide | `PEQ_HIDE_PRIMARY` 1, `_SECONDARY` 2, `_TERTIARY` 4 (MCModel +8 bit 0 of the signal slot's models) |
| 59 | u8 reserved[5] | zero |

### Barn monsters out with another player (`companions.c`)

A barn monster is one record of `g_MonsterFarmTable` (+0xE98FB0, 36 B: +21 home room, +22 current room, +32 flags: 0x100 in a party, 0x80 has an actor here). `CompState` byte 54 carries the record + 1. While another player has record r out (party or mount), a barn actor of r on this PC (`g_farmMonsterMng` +0xE9ABE0, +256, 11 slots) is suspended: no tick, hidden, no hit volumes, destroy wrapped; it resumes when the record is put away, the player leaves, or its stream is 10 s old. Nothing is written to the monster table on the receiving side. When a guest leaves, the host returns the monsters it had out home in the shared table (`companions_return_monsters`), as the game's dismiss does.

## 8. Friendly fire (`pvp.c`)

Off by default; session option `friendly_fire`. With it on, this PC's attacks hit the other players' puppets here, and the victim takes the hit on its own PC through the game's own `Combat_ResolveHit` (+0xA2A50): defence, element, crit, status procs, flinch, knockback, i-frames and KO.

**Hit system.** A hit volume is 448 bytes: +0x88/+0x89 priorities, **+0x8A channel bit**, **+0x8B test mask**, +0x8C flags (1 collidable, 2 inactive, 0x408 connected, 0x40000000 done), +0x90 owner, +0x98 attacker handler, +0xA0 target handler, +0xB0/+0xB2/+0xB4 position, +0x130..+0x162 AttackInfo fields. Actors own body +0xE8, AttackInfo +0xF0, +0xF8. Each frame `Actor_PostTickEnvironmentalAndStatusDamage` (+0xA0530) registers volumes with `HitTask_RegisterChildTaskInChannels` (+0x243000) into the pool `g_hitTaskScratchState` (+0xE9E778: +0 pool, +0x30 u16 count); `HitTask_Tick` (+0x243260) pairs channels, and `Hit_InvokePairHandlersAndRecordRecentHitId` (+0x244010) calls `a[+0x98](a, b)` then `b[+0xA0](a, b)`. Player body = ch0 testing ch0/ch2; player weapon = ch1 testing ch2 (monster bodies); monster weapons test ch0. **Channel 7 (0x80) is never set by the game.**

**Attacker PC.** `pvp_tick` registers each visible puppet's body volume once per frame with `+0x8A = 0x80` (ch7), `+0x8B = 0`, no handlers, position as the real post-tick writes it. Only slot 0's AttackInfo tests ch7 (`g_playerActor[0]+0xF0 +0x8B |= 0x80`, cleared when off); spells copy the caster's masks, so slot 0's spells test it too. Companions, monsters, NPCs and thrown items never see a puppet, and monster targeting scans `g_playerActor[]` only. The attacker handler call is patched (17 bytes at +0x2440BC) to call `pvp_pair_cb(a, b)`: when `b` is in ch7 and the attack's owner (through the projectile parent chain) is `g_playerActor[0]`, it records a `PvpHit` and returns 0, so the game records the hit (one per armed window) and sets the connected bit; it plays hit-stop 5/5, spark (action 2) + flash (3) and `SE_ATTACK_01` (0x1002279). Every other pair calls `a[+0x98](a, b)` as before.

**Victim PC.** `pvp_apply_incoming` queues; `pvp_tick` applies when the field is ready, no scene, the task pool is not paused, the room matches and the attacker's puppet exists (waits up to 90 frames, then `PVPR_DROPPED`; hits more than 400 units away are dropped). It builds an AttackInfo in a static 448-byte buffer (`+0x8C = 0x201`, owner = the attacker's puppet here, `+0x98 = Combat_ResolveHit`, anchor, +304..+354 from the message), dresses the puppet as the attacker (`flags +0x10 = 8`, `control_flags &= ~0x40000020`, `misc_combat_flags` 0x10000 from the message, height 0, stats+72 = sent crit, stats+408 → a stand-in accessory record with the attacker's special bits), calls `Combat_ResolveHit(fake, g_playerActor[0]+0xE8)`, restores the puppet's whole `Actor_t` (600 B), its stats block (608 B) and slot 0's +288 (last attacker), and queues a `PvpResult` (HP lost, KO bit). The attacker shows it with `DamageNumber_Spawn` over the puppet. Knockback goes away from where the attacker's puppet stands on the victim's PC.

**Damage model.** Raw attack on the attacker's PC (AttackInfo +324 from `Attack_PopulateAttackInfoFromWeaponAndStatus` +0xAB7A0 for melee, `Combat_FillAttackInfoFromEffectKind` +0xED2D0 for spells), defence on the victim's PC (`Combat_ComputeDamage` +0x95A70). Known differences: spells are replayed with a non-projectile owner (fire's melee-only ×4352/4096 boost is pre-divided out; light spells get the melee-only defence ×0.875); HP drain heals the puppet, not the attacker; no weapon or element XP on hit; heal attacks heal the victim; the attacker sees no flinch until the victim's state arrives.

**`PvpHit`** (80 B, `PVP_VER` 1): u8 victim, u8 version, u16 room, u16 flags (`PVPF_PROJECTILE` 1, `PVPF_OWNER_BOOST` 2), u16 crit_q12 (stats+72), i32 att_x/att_y, i16 anchor_x/anchor_y (volume +176/+178), u32 atk_flags (+320), i32 base_atk (+324), i32 mult_q12 (+328), i32 kb_x (+304), kb_speed (+308), launch (+312), launch_add (+316), i16 kb_strength (+332), u16 hunger (+334), u16 proc[7] (+340..+352), u16 hp_drain (+354), u32 acc_bits, u32 serial (+4), u8 reserved[4]. **`PvpResult`** (12 B): u8 attacker, u8 flags (`PVPR_APPLIED` 1, `PVPR_KO` 2, `PVPR_DROPPED` 4), u16 reserved, i32 damage, u32 serial.

Not handled: thrown items and farm tools never hit puppets; spells with hard-coded masks (`MagicEffect_Slot83/90/166/192`) don't either; no PvP rules beyond the game's. Homing spells of slot 0 may curve toward a puppet (`Combat_FindNearestEnemyTo` +0x138720 uses the caster's mask).

## 9. Container locks (`locks.c`)

A shared box can be open on one PC at a time. The host owns the table `s_owner[page]` (0 host, 1..3 guests, −1 free; its own requests go through it directly). Mask bit = 1 << page index (3 fridge .. 10 shop box).

**How the game opens a box.** A furniture script runs op 375 `TriggerWorldInteractionAction(id)` (or op 376, the calendar variant), which writes the id to `g_currentSceneContext +25` and calls `World_DispatchInteractionEvent` (+0x1F75B0) → `World_FireTrigger` (+0x87580, sets GSF 0x800) → `Script_DispatchAction` (+0x4CCF0) spawns the screen. No other code reaches these triggers.

| OpenMenu id | Screen | Box (page) |
|---:|---|---|
| 23 | `rf4Storage` (right page type = work +1208) | fridge (3) |
| 12 | `rf4Storage` | storage chest (4) |
| 45 | `rf4Storage` (rune page on the left) | bookshelf (5) |
| 54 / 55 / 56 | `rf4Storage` | weapon rack (6) / wardrobe (7) / tool box (8) |
| 53 | `rf4Storage` | shipping bin (9) |
| 74 | `rf4Storage` | shop box (10) |
| 14, 16-22, 58-73 | `CraftStationMenuTask` | every box in `Inventory_CollectAllPages` |

**Open (op 375/376).** Op return contract: 1 = run again next frame, 0 = done. If the op's state bits (+56 & 7) are non-zero, or the id is no box or station, the original runs. Otherwise the hook sends `M_LOCK` once and returns 1 (the script waits, the game keeps ticking). Granted → the original runs. Refused or no reply in 180 frames → toast "Someone else is using this." and return 0 (nothing spawned). A craft station opens with the boxes it got (`LK_ACQUIRE_ANY`) and the toast "Some storage is in use by someone else."; `collect_hook` hides the missing boxes.

**Close.** `locks_tick` watches GSF 0x800, cleared by `Game_TickAfterFadeOutInitTwinFadeInAndInterrupt` (+0x87D16) after the return fade; boxes are released 10 frames after it drops. The release (10 frames) is longer than the delta period (6), so the last item changes travel ahead of it on the ordered channel; a grant also goes out 10 frames after it is decided, so the requester first gets the previous holder's contents. A denial goes out at once.

**Op 428** (quest item take): acquires every shared box except the shop box, all or nothing, runs the original, releases. Refused: it keeps asking every 30 frames with one toast "Waiting for someone to close their storage." (it cannot be skipped: the script would pay without taking).

**Deposits** (held item thrown at a box) never wait and are never refused. A guest sends `M_DEPOSIT` and clears its hand as a success does (`Item_PackSlotFields(slot, 0, 0, 0)`, slot +24 kept). The host applies it with `Inventory_AddItemToPage` (+0x46640), or queues it (up to 128) while another player holds that box. What does not fit returns in `M_DEPOSITBACK` to the depositor's bag; anything left is logged as lost. So two deposits into the bin never overwrite each other.

**Players leaving.** `locks_player_left(peer)` (disconnect, `M_LOADED`) frees its boxes and drops its replies; its queued deposits are kept. `locks_reset()` on world unload and when a guest's host leaves. A guest without a session passes everything through. The host keeps its table even when alone, so a guest who joins while the host is in a box finds it locked.

Side effect in a session: unequipping with a full bag no longer falls back into the boxes, and crafting sees only the boxes it got.

**Test knobs** (read once at install): `RF4MP_LOCKTEST=busy=0x10,frames=1800,delay=20` (a pretend player 3 holds the masked boxes for `frames` after the world loads; the host's own grants arrive `delay` frames late) and `RF4MP_LOCKTOAST=1` (the deny toast via `Toast_SpawnInstantMessage` +0x4BF20; off by default because the game only uses it in a dev-gated path).

## 10. Options and the in-game panel

`options.c`. Session options belong to the host: it edits them, stores them in `rf4mp.ini [options]`, and sends them as `M_OPTIONS` bits on connect and on every change; a guest never stores them and shows them greyed out. Per-PC options are each player's own. `mp.c` applies a change on the game thread when `options_version()` moves (`apply_options`).

| Id | Key | Default | Scope | Effect when applied |
|---|---|---|---|---|
| 0 | `shared_gold` | 1 | session | `ss_set_region_enabled("gold")`; off: each player's gold is their own, carried in payload v3. Turning it back on makes the host send full snapshots (the host's amount). A disabled region is left out of snapshots and deltas. |
| 1 | `shared_materials` | 1 | session | same for `materials` (lumber, stone, compost) |
| 2 | `friendly_fire` | 0 | session | `pvp_set_enabled` (§8) |
| 3 | `sleep_together` | 1 | session | on: the host's bed waits for every guest; off: the host's bed decides (§3) |
| 4 | `show_players` | 1 | this PC | off: puppets are removed and `M_PLAYER` is ignored |

**Panel** (`overlay.cpp`, Dear ImGui in `third_party/imgui`). RF4S renders through SDL2 with a core-profile OpenGL context. The mod replaces two RF4S.exe import-table entries of `SDL2.dll`: `SDL_GL_SwapWindow` (just before the swap it draws the panel with the OpenGL3 backend, which saves and restores the GL state it touches; GLSL `#version 150` on GL ≥ 3.2, else 130) and `SDL_PollEvent` (while the panel is open, keyboard 0x300..0x303 and mouse 0x400..0x403 events are swallowed). The game window's WNDPROC is subclassed to feed ImGui's Win32 backend; the window is found from `wglGetCurrentDC`. While open, the tick hook also clears the pad block's edges, high bits, key bits and sticks, so the player does not move. F9 toggles it. It shows the session line (`mp_status`), one row per player (`mp_player_row`: synced or joining, ping, in bed), the session options and the per-PC options, with Segoe UI scaled to the window height; ImGui writes no ini file. When closed, the hooks only call the originals.

## 11. Quality-of-life fixes (`fixes.c`, every mode, also `mode=off`)

| Fix | ini `[fixes]` | Site | What |
|---|---|---|---|
| Frame limiter | `frame_limiter=1`, `frame_limiter_threshold_ms=2` | `call [__imp__Thrd_yield]` at +0x1A7C0 inside the 16 ms spin loop of `MageApplication_RenderScreen` (+0x1A794, 94 bytes checked) | a cave: `SDL_Delay(1)` (thunk +0x3F9FD6) while more than the threshold remains (`g_lastFrameTime` +0xDEF550 + 0.016 − now), else `_Thrd_yield` (+0x443150). Same 60 fps; measured 77% → about 30% of a core. |
| Return to Title crash | `return_to_title_fix=1` | `call SaveLoadMenu_RefreshTitleLabelFont` at +0x157D84 in `rf3MenuSaveLoad_TickReturnToTitleFade` | NOP 5 bytes (docs/43 §10 "Fix A") |

## 12. Testing

**Always use a copy of the saves.** `storage=<folder>` / `RF4MP_STORAGE` points the game at a base folder holding `Rune Factory 4 Special\`. Two RF4S instances on this VM crash VMware's SVGA 3D driver (`vm3dmp.sys`), so two-game tests need a second PC; the bot guest covers the host side meanwhile.

**Unit tests** (host-only, no game):

- `tests/net_test.c` (`build_net_test.bat`): handshake + accept blob, rejection and hostname lookup, unreliable, 10,000 ordered messages each way, a 4 MB message, 20% loss + reordering with a 2 MB message inside 3,000, throughput at 100 ms RTT clean and with 1% loss, a frozen game thread keeps the link while a silent peer times out, three guests with a fourth turned away, broadcast, leave + rejoin, shutdown.
- `tests/state_sync_test.c` (`build_state_sync_test.bat`, `/W4 /WX`): one host and two guests with fake images and pointer-reached blocks; every rule and addressing mode, crossing messages, rebinds, host-only restore; checks the real catalogue (61 regions, 137,133 bytes; full snapshot bound 140,439).
- `tests/sidecar_test.c` (`build_tests.bat`): the sidecar container.

**`mode=local`** (§3): puppet echo 30 frames late, 32 units right; PvP hits on the echo; lock test knobs.

**Bot guest** (`tests/bot_guest.c`, `build_bot.bat`): `bot_guest.exe <RF4S.exe> <slot file> [host] [port] [seconds]`. It joins with RF4S.exe's identity, receives the save folder, reports the slot as loaded, applies the full snapshot to a fake memory image, echoes the host's player state back 48 units to the left (the host sees a puppet), adds 500 G through a `gold` delta after 15 s, reports `PF_IN_BED` at `BOT_BED_AT` seconds (0 = never) and runs its own night when it sees the host's `PF_NIGHT` while in bed, and logs every received delta by region. It also reads a command file (`bot_cmd.txt` or `BOT_CMD`), one command per line: `bed 1/0`, `gold N`, `dump F`, `tile F S w0 w1 w2`, `till F X Y`, `clear F S`, `quit` (fake crop-tile blocks make tile deltas work).

**Verified in game (2026-10-20):**

- `mode=local`: puppet walk, animation and weapon in hand.
- Host + bot: join, full snapshot, clock deltas, the +500 G gold delta reaching the host, puppet spawn and despawn, shared gold off leaves gold out of the snapshot.
- ImGui panel: renders, and the mouse works (the user clicked it).
- Friendly fire on the echo: hits applied with damage 14-16 and knockback.
- Locks and world refresh installed with no regression in normal play.
- QA pass (host + bot, `mode=local`): the nights handshake (host waits in bed, sleeps when the bot is in bed, morning snapshot sent, day 9 → 10 at 6:00); cancel leaves the bed with no night; container lock refusal on the shipping bin with the toast, opening after release; event gating (a map-enter scene refused while held, restarted after release); live crop refresh (debris removed and soil tilled by the bot appear on the host's farm without a reload); shared monsters with the echo (mirrors, hits applied on the authority, kill and despawn); companion copies beside the echo; leaving a map with mirrors and copies present.

**Not yet verified:** two real game instances on two PCs; a guest skipping the daily work; clock day jumps; the rider seated on a mount (the test save has no mount); the lock grant delay on a free box; event parking. Also untested: a guest's character applied from the sidecar in the state-sync build, the host's save writing guest records, `Toast_SpawnInstantMessage` in the field.

## 13. Status and open items

| # | Milestone | State |
|---|---|---|
| S0 | Proxy DLL, exe check, tick hook, log, fixes | done |
| S1 | UDP transport (`net.c`) | done, unit-tested |
| S2 | State-sync engine + catalogue | done, unit-tested; verified with the bot |
| S3 | Join: storage redirect, save-folder transfer, slot check, full snapshot, deltas | done; verified host + bot |
| S4 | Own character on slot 0, payload v3, sidecar | done; not yet verified in game in this build |
| S5 | Puppets (transform, clips, gender/outfit, held models, carried item, riding hide) | done; verified local + bot |
| S6 | Shared nights, lone night resync, host day advance, clock rules | done; not verified |
| S7 | Options + ImGui panel | done; verified |
| S8 | Friendly fire | done; verified on the echo |
| S9 | Container locks | done; installed, refusals not verified |
| S10 | World refresh, guest day-work gates, town-event repair | done; installed, refresh not verified |
| S11 | Two-PC test | todo |
| S12 | Relay or NAT punch; 3-player test; dedicated server (§14) | todo |

**Open items**

1. **Options at join are lost:** the host sends `M_OPTIONS` before `M_SAVES`, but the guest's join loop (inside `SHGetFolderPathA`) drops every message that is not `M_SAVES`. The guest then uses its own ini values for the session options until the host changes one. Fix: resend `M_OPTIONS` with `send_full`, or keep it in the join loop.
2. **Story triggers are not held** while another player runs a story event: the sender sets `PST_BUSY` while a scene runs, but no receiver reads it. A town event is shared through `request_word` bit 0x4, which already refuses the other player's talk starters while a sub-event runs; a stale bit after a dropped session would block events (the host repair covers it).
3. **The guest's save menu is not blocked;** it writes into the redirected copy (discarded next join) and uploads the character.
4. **Shift+F10 does not call `locks_reset`** (a guest disconnect does).
5. **Held item at actor +496 (+0x1F0):** the payload saves it as the held item, but `Actor_PreTickFrameCleanupAndDecay`'s food-buff timer clears it, so it may be the eaten-food record. Check before relying on it.
6. Conflict risks of §5 (monster_table churn, field_objects allocation, two-guest tilling, loaded monsters, uncertain classes).
7. `world.c` uncertain parts: `RecomputeTileLink`/`FinalizeWriteState` called from the frame hook (sprite duplicates or the release-ring assert); whether `GSF_ARRIVING|GSF_FADE` covers the whole room transition (furniture spawn race); record push with HP above a stale max (derived stats until respawn); a guest skipping `Calendar_OnDayBoundary_RefreshMonsterFarm` (roster timers +56); `Day_RefreshNpcSchedules(0, NULL)` alone; `Map_RollAndRespawnDaily` really hourly.
8. Puppet: no minimap marker or name tag (needs a new widget built like `MiniMap_BuildInitialIcons` +0x139160 and a hook after `MiniMap_Tick`); no face/secondary animation; effect belts left as created; riding hides the puppet.
9. Lock checks: deny path ends the interaction cleanly; several frames of op 375 returning 1; GSF 0x800 held for the whole screen.
10. `rf4_sys.sav` data (Rune Medals, achievements, slot names) is not covered.
11. `rf4s.h` still defines lockstep-era addresses (camera, view, video, menus, RNG) that no file uses; §15 lists only what the code uses.

## 14. Future: dedicated server (after everything runs)

Goal: a CLI server on a VPS, running 24/7, with time stopped while nobody is connected. State sync makes this easier than lockstep did: the host already owns the world, and guests already join late with a full snapshot.

- **Headless host.** RF4S.exe plus the mod in a `mode=server` with no local player and drawing skipped. The game probably still needs a GL context for asset loading: native on a Windows VPS, or Wine plus a virtual display and software GL on Linux. It needs a legitimately owned copy, and the game starts through the Steam API, so Steam runs logged in there (no bypass).
- **Late join.** Already handled: `M_SAVES` at connect, then a full snapshot of the live world after the guest loads. No reload cycle is needed.
- **Slot 0.** Every player is slot 0 on their own PC, so the server's slot 0 has no player behind it. Every real player, the world owner included, would be a guest with a sidecar record (`guest_id` is the identity). Open: what the server's own slot 0 does meanwhile, since the world only ticks in the field.
- **Day work.** The server runs the day processing like any host. Nights already wait only for synced guests.
- **Idle.** With no players connected, the server pauses its clock (or does not tick), so the world is frozen.
- **N players.** Peers are host-relayed already. The party array no longer limits players (puppets are outside it); the transport's 3-guest limit and `MAX_PEERS` (4) would grow.
- **Keep the door open now:** keep messages host-relayed, keep "hosting machine" separate from "slot-0 player", and keep player identity = guest ID.

## 15. Structures touched

Every RF4S.exe data structure, function and code site the mod uses. Offsets are bytes from the structure start. "→" = pointer. Files are under `src/`.

| Item | RF4S.exe+RVA | Offsets / bytes used | File |
|---|---|---|---|
| **Globals** | | | |
| `g_playerActor[3]` | +0xE15078 | `Actor_t*[3]`; [0] = this PC's player | mp.c, puppet.c, pvp.c, world.c |
| party ActorInner array `g_partyInner` | +0xE15090 | `ActorInner_t*[3]`, adjacent to `g_playerActor` (creator's index 3); saved/restored | puppet.c |
| `g_gameMainTask` | +0xE12878 | `Task_t*`; parent of puppets; work (+0xB0) +8 bit 1 | puppet.c, world.c, locks.c |
| `g_currentMapTask` | +0xE15188 | non-NULL in the field | mp.c, puppet.c, pvp.c, world.c |
| `g_currentScene` | +0xE98FA8 | non-NULL in scenes/events | mp.c, puppet.c, pvp.c, world.c |
| `g_globalGameStateFlags` | +0xE94F6C | u32: 0x8000000 fade, 0x800000 arriving, 0x400000/0x1000 not in game, 0x800 field menu | mp.c, puppet.c, pvp.c, world.c, locks.c |
| `g_currentRoomId` | +0x9EC578 | u16 base room id | puppet.c, pvp.c, world.c |
| `g_inputSuppressedFlag` | +0xE94FD3 | u8 | world.c |
| `g_itemDatabase` | +0xE6EED0 | → pages at +0x00..+0x50 (§5): header +0 → slots, +8 u16 count; slot 48 B: +0..+27 item, +24 kept on deposit, +28 flags | mp.c, locks.c, state_regions.h |
| `g_goldAndMaterials` | +0xE94FA0 | u32 gold, lumber, stone, compost | mp.c, state_regions.h |
| `g_playerEquipmentBonus` | +0xE7294C | 100-byte player record | mp.c, puppet.c |
| `g_saveConfigFlags` | +0xE704B0 | u32 bit 0x40 = Newlywed bank | mp.c |
| `g_itemDiscoveredBitset` | +0xE94110 | u32 word saved/restored around `Item_SpawnVisualTask` | puppet.c |
| `g_fMenuTask` | +0xE94FD8 | `Task_t*` (HUD); NULLed during puppet destroy | puppet.c |
| `g_hitTaskScratchState` | +0xE9E778 | +0 pool (256 ptrs), +0x30 u16 count | pvp.c |
| `g_currentMapTiles` | +0xE95D50 | "ffarm" work: +4 displayed field, +72 tile ptrs, +144 soil ptrs, +216 object records, +224 dynamic tiles, +9 count | world.c, state_regions.h |
| `g_mapEntityRegistry_64slots` | +0xE95D60 | 64 × {dword0 item/active/room, dword1 y/x} | world.c, state_regions.h |
| villager table (`g_gameGlobalsSlotTable.entries[0]`) | +0xE9C490 | → `NpcFriendshipEntry_t*` [id]; +64 actor | world.c, state_regions.h |
| `g_farmMonsterMng` | +0xE9ABE0 | → +0 names, +250 count, +252 fodder, +256 11 × slot work* (slot +0 = actor) | world.c, state_regions.h |
| npc_bonus records | +0xE729B0 | 27 × 100 B | world.c, state_regions.h |
| monster_bonus records | +0xE7343C | 200 × 100 B | world.c, state_regions.h |
| request word (`g_npcDailyRequestArray` slot 0) | +0xE9AC50 | u16 bit 0x4 | world.c, state_regions.h |
| `g_gameFlagsBuffer` | +0xE9E4B0 | → header; REG_SUBEV_NOW bit 162 width 9 via `GameFlags_ReadField` | world.c, state_regions.h |
| `g_calendarTask` | +0xE96008 | `Task_t*` → work +0xB0: +4 minute .. +20 year (written by `clock_write_hook`) | state_regions.h, mp.c |
| `g_weather` | +0xE96010 | → +0x38, +0x40..+0x53, +0x70..+0x77, +0x778, +0x781 | state_regions.h |
| other shared-world bases | +0xE94F98, +0xE94F76, +0xE9C498, +0xE90F61, +0xE914FC, +0xE94218, +0xE9E3B0, +0xE9B308, +0xE3CBB7, +0xE9AC52, +0xE98DE4, +0xE9AC08, +0xE9AC10, +0xE9AC28, +0xE9ABF8, +0xE9AC40, +0xE956A0, +0xE98FB0, +0xE92F94, +0xE6F100, +0xE943B4, +0xE98F88, +0xE942AC, +0xE942F4, +0xE956B0 | as in §5 | state_regions.h |
| `"furniture"` task name string | +0x4E5528 | compared with a task's name | world.c |
| pad block | +0xE98D10..+0xE98DD8 | +0x00..+0x0B edges, +0x28 high bits, +0x38 held key bits (`BTN_CANCEL` 0x800), +0x38..+0x4B key/analog/sticks cleared while the panel is open | mp.c, sleep.c |
| `g_lastFrameTime` | +0xDEF550 | double | fixes.c |
| `__imp__Thrd_yield` | +0x443150 | IAT slot called by the cave | fixes.c |
| `SDL_Delay` import thunk | +0x3F9FD6 | called by the cave | fixes.c |
| `g_sceneActionHandlerTable` | +0x4DB790 | slots 204 (+0x4DBDF0), 375 (+0x4DC348), 376 (+0x4DC350), 428 (+0x4DC4F0) | sleep.c, locks.c |
| `g_currentSceneContext` | +0xE3CB10 | the script ops' context argument: +25 interaction id, +56 & 7 op state (ops 375/376), byte 161 bed sequence state | locks.c, sleep.c |
| **Structures** | | | |
| `Task_t` | via the globals | +0x18 → pool (+112/+116 paused), +0x20 flags (0x100 kill), +0x30 pre-tick, +0x38 tick, +0x40 post-tick, +0x48, +0x50 destroy, +0x58 parent, +0x60 first child, +0x70 next child, +0xB0 work | puppet.c, pvp.c, world.c |
| `Actor_t` (600 B) | via `g_playerActor`, puppets | +0x10 flags (0x4000 riding, 0x100 projectile, 0x10 item), +0x20 model, +0x48 anim-end cb, +0x50 height, +0x54 room, +0x58/+0x5C x/y, +0x60 depth, +0x88..+0x90 scale, +0x9C facing, +0x9E, +0xA2 tilt, +0xCC/+0xD0 render offsets, +0xE8/+0xF0/+0xF8 hit volumes, +0x108 carried/mount, +0x120 (288) last attacker, +0x130 stats, +0x138 skills, +0x1A8 ActorInner, +0x1CC action state, +0x1D0 clip, +0x1D8 model, +0x1E8 (488) outfit, +0x1F0 (496) held item, +0x220/+0x222/+0x22C bases, +0x238 (568) control flags (0x8000000 Lest, 0x40000000 dying, 0x20), +0x23C misc combat flags, +0x250 signal slot (+224/+232/+240 models), +486 tame/monster slot | mp.c, puppet.c, pvp.c, world.c |
| stats block (608 B, actor +0x130) | | +0..+27 live (HP +0, RP +4 Q12, +8), +72 crit, +178 carried id, +180/+182/+184 held-model ids, +248/+256/+264 equip tasks, +408 accessory record, +416..+515 record (level +440, xp +444) | mp.c, puppet.c, pvp.c, world.c |
| `ActorInner_t` (0x7D0 B) | actor +0x1A8 | +0x08 slot index, +0x758 action flags (0x40108 input locked), +1855 watering can | mp.c, puppet.c |
| model `GfxCtrNode_t` (actor +0x20) | | +8 flags (bit 0 hidden, bit 2 loop), +384 rate, +392 time | puppet.c |
| equip task work | stats +248/+256/+264 → task | +32 bit 0x20000 forced hidden | puppet.c |
| hit volume (448 B) | actor +0xE8/+0xF0 | +4 serial, +0x8A channel, +0x8B mask, +0x8C flags, +0x90 owner, +0x98/+0xA0 handlers, +0xB0..+0xB4 position, +304..+354 AttackInfo | pvp.c |
| farm tile (64 B) | `g_currentMapTiles` +72 | +0..+11 synced, +8 hits, +16 → object record, +24, +32 sprite (+964 fade bits), +40, +42..+47, +56 | world.c |
| calendar work | `g_calendarTask` +0xB0 | +4..+23 synced; +0x48 / +0xC8 callback tables | mp.c, world.c |
| furniture actor | child of `g_gameMainTask` | +8 item+2048, +88/+92 place, +560 slot | world.c |
| bed op VM | op 204 argument | vm +52 stack top, vm +40 stack | sleep.c |
| **Functions called** | | | |
| `Calendar_SetAbsoluteDateTimeAndAdvance(u32[6])` | +0x19C1F0 | host: another day | mp.c |
| `Actor_ReapplyEquipmentAndRecomputeStats(actor)` | +0x16CF80 | after the payload apply | mp.c |
| `Player_PostLoadRefreshEquippedSlots(actor)` | +0x16DB40 | HUD icons | mp.c |
| `Player_CreatePlayerActorTask(parent)` | +0x164980 | `41 56 48 83 EC 40 B2 3E E8 43` | puppet.c |
| `Player_DestroyPlayerActorTask` | +0x164FE0 | `48 89 5C 24 08 57 48 83 EC 20` | puppet.c |
| `Actor_PreTickFrameCleanupAndDecay` | +0x9FC90 | `48 89 5C 24 18 48 89 74 24 20` | puppet.c |
| `Actor_SyncSceneNodeTransformAndAnim` | +0xA0F60 | `40 55 56 57 48 8D 6C 24 E0 48` | puppet.c |
| `Actor_ApplyAnimArchiveToWidget` | +0x1B6390 | `48 85 C9 0F 84 6B 03 00 00 55` | puppet.c |
| `nsFileArchive_Load` / `nsFileArchive_Release` | +0x241A50 / +0x241B80 | `48 89 5C 24 08 48 89 6C 24 10` / `40 53 57 41 56 48 83 EC 40 48` | puppet.c |
| `Resource_AttachToTask` | +0x9F100 | `48 89 5C 24 08 48 89 74 24 10` | puppet.c |
| `Actor_EquipStartingItemByNpcParam` | +0xD4630 | `48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57` | puppet.c |
| `Item_SpawnVisualTask` | +0xE9A20 | `40 56 41 56 48 83 EC 28 4C 8B` | puppet.c |
| `CarriedItem_TickSpriteFollowCarrier` / `Cloth_RenderSegmented` (stored only) | +0xEC520 / +0xEC8E0 | `48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 70 48` / `41 54 41 56 41 57 48 81 EC 00` | puppet.c |
| `Combat_ResolveHit` | +0xA2A50 | `48 89 5C 24 18 55 56 57 41 54` | pvp.c |
| `HitTask_RegisterChildTaskInChannels` | +0x243000 | `4C 8B 05 71 B7 C5 00 4C 8B D1` | pvp.c |
| `Action_TriggerAttacker` | +0xB55B0 | `48 89 6C 24 10 48 89 74 24 20` | pvp.c |
| `DamageNumber_Spawn` | +0xB57F0 | `85 D2 0F 84 1A 03 00 00 53 55` | pvp.c |
| `Player_CheckStatusFlag` | +0xB24C0 | `40 53 48 83 EC 20 8B DA 48 85` | pvp.c |
| `Sfx_PlayAtWorldPos` | +0xA4770 | `48 89 5C 24 10 48 89 6C 24 18` | pvp.c |
| `Inventory_AddItemToPage` | +0x46640 | host deposits | locks.c |
| `Item_PackSlotFields` | +0x41C10 | guest clears its hand | locks.c |
| `Toast_SpawnInstantMessage` | +0x4BF20 | deny toast (optional) | locks.c |
| `FarmTile_DestroyAndClear` | +0x190BD0 | | world.c |
| `FarmTile_QueueSpriteForDeferredRelease` | +0x1905A0 | | world.c |
| `Crop_FinalizeTickResolve` / `Crop_FinalizeWriteState` | +0x190C00 / +0x1908C0 | | world.c |
| `MapEntity_RecomputeTileLink` | +0x190190 | | world.c |
| `TileObject_SpawnFurnitureVisualTask` | +0x191670 | | world.c |
| `Effect_SpawnSixRandomScatteredDirtCloudsAroundActor` | +0x191F30 | | world.c |
| `Task_MarkForDestruction` | +0xA17A0 | | world.c |
| `Actor_TickPendingDestroyCountdown` (compared) | +0xA1850 | dying test | world.c |
| `Day_RefreshNpcSchedules` | +0x226B40 | | world.c |
| `Sleep_RestPlayerAndVillagers` | +0x1679F0 | guest's part of the day | world.c |
| `GameFlags_ReadField` | +0x1D74B0 | | world.c |
| `Map_PopulateEntitySlot` / `Tile_GetAttrAt` | +0x1876F0 / +0x1933D0 | guest tilling | world.c |
| `Crop_AdvanceAllTilesForSleep`, `Calendar_OnDayBoundary_RefreshMonsterFarm`, `Map_RollAndRespawnDaily` (compared) | +0x185F50, +0x1808D0, +0x184DF0 | callbacks skipped on guests | world.c |
| **Code sites hooked or patched** | | | |
| frame input poll in `Engine_TickFrame_WithPacing` | +0x89587 (E8 → `Input_TickPadStickPointerAndMotion` +0x1C1780) | tick hook | mp.c |
| save apply | +0x83DB6 E8, +0x82478 E9, +0x1549FE E8 (→ `rf3BackupLoadDataApply` +0x7F770) | world loaded; returns the original value | mp.c |
| title boot task init | `lea rdx` at +0x829A1 (→ `Boot_TitleMode_FlagWorldResetPlayer` +0x82A10) | thunk clears world loaded | mp.c |
| slot load | +0x157FB5 (E8 `rf3BackupLoadJustInit` +0x80AB0), +0x157F35 (E8 `rf3BackupContinueJustInit` +0x81010) | slot file + sidecar read | mp.c |
| slot save | +0x157A70 (E8 `rf3BackupSaveInit` +0x80630) | sidecar write / guest upload | mp.c |
| shipping | +0x85710 (E8 in `Calendar_TimeAdvance`), +0x1EF780 (E8 in `Player_SleepInBed`) → `ShippingBin_ProcessOvernight` +0x5F000 | guest returns 0 | mp.c |
| `SHELL32!SHGetFolderPathA` | import table | storage redirect / `storage` | mp.c |
| `SDL2!SDL_GL_SwapWindow`, `SDL2!SDL_PollEvent` | import table | panel draw / input swallow | overlay.cpp |
| op 204 slot | +0x4DBDF0 (8-byte pointer, expected `Bed_TickSleepSequence` +0x205CC0) | bed waits | sleep.c |
| overnight | +0x205E58, +0x206633 (E8 → `Player_SleepInBed` +0x1EF6E0) | night begin/end | sleep.c |
| op 375 / 376 / 428 slots | +0x4DC348 (→ +0x211AF0), +0x4DC350 (→ +0x211C20), +0x4DC4F0 (→ +0x20FEC0) | box open / quest take | locks.c |
| `Inventory_CollectAllPages` callers | +0x47521, +0x477A5, +0x54AC3, +0x55382, +0x702CF, +0x72B36, +0x73CC1, +0x73DCB, +0x757D3, +0x77E90, +0x78342, +0x78835, +0x79350 (E8 → +0x48900) | hide boxes not held | locks.c |
| deposits in `Item_UseOrGiveToActor` (+0x1F9BD0) | +0x1F9E2D, +0x1FA06A, +0x1FA117, +0x1FA177, +0x1FA22A (E8 → `Inventory_AddItemToPage` +0x46640) | host-run deposits | locks.c |
| pair handler call in `Hit_InvokePairHandlersAndRecordRecentHitId` | +0x2440BC, 17 B: `48 8B 83 98 00 00 00 48 85 C0 74 0D 48 8B CB FF D0` → `48 8B CB 48 8B D7 E8 <thunk> 66 0F 1F 44 00 00` | `pvp_pair_cb` | pvp.c |
| `Day_OnAdvance` calls | +0x85815 (`Calendar_TimeAdvance`), +0x85D54, +0x85D6C (`Save_SnapshotCalendarAndFriendship`) (E8 → +0x85A60) | guest skip / host day notice | world.c |
| calendar callback calls in `Calendar_FastForwardForSleep` | +0x19BF28 (6:00), +0x19BF49 (hourly): `48 8B 4F 08 FF D0` → `E8 thunk; 90` | callback gate | world.c |
| tilling | +0x189FEB (E8 → `Map_ForceSpawnAtFirstFreeSlot` +0x1878A0) | guest tills from the end | world.c |
| farm-monster tool hit | +0x1807EB (E8 → `TileObject_ApplyToolHit` +0x18A7D0) | guest returns 0 | world.c |
| weather field effects | +0x19D9C5 (`Weather_TimeAndWindTick`), +0x19E015 (`WeatherTask_Tick`) (E8 → +0x19E780) | guest skips | world.c |
| frame limiter | +0x1A7C0 `FF 15` call → cave (loop +0x1A794, 94 B checked) | every mode | fixes.c |
| Return to Title fix | +0x157D84 `E8 B7 D4 FF FF` → NOP | every mode | fixes.c |
