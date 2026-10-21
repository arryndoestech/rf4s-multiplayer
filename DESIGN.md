# RF4S Online Multiplayer: Design

> **Purpose.** Architecture, session flow, protocol, the shared-world catalogue, the per-feature designs (puppets, companions, character models, shared monsters, friendly fire, container locks, story events, options and HUD), and the record of every RF4S.exe structure, function and patch site the mod touches (§20).
> **Verified** Every RVA was read from the RF4S.exe IDB (read-only); every patched site's bytes and every called function's first bytes are checked at runtime before the mod uses them. Protocol and session details were read from the code (`src/`, `tests/`) on 2026-10-20.
> **Status.** 2026-10-20: state-sync build on branch `state-sync`, `PROTO` 19. Quick join (§3) verified in game with the game as the guest against `tests/bot_host.exe`. Verified in game: `mode=local` (puppet, friendly fire, shared monsters with the echo, companion copies, character models), host + headless bot guest (join, snapshots, deltas, puppets, options, nights, locks, crop refresh, allocation, barn suspension), the ImGui panel (two QA passes, §17). Not yet run: two real games on two PCs (§18).

All addresses are `RF4S.exe+RVA`. "file +0xNNNN" is a field's offset in `rf4_sNN.sav`; the live save buffer `g_slotSave_checksum` (+0xE728F8) is file +0.

## 1. Goal

Up to 4 players (the host and 3 guests) on separate PCs share one world over the internet. The host's save is the world; there is no dedicated server (§19 is the future plan). Each player runs their own game: players can be on different maps, and menus, dialogue, the HUD and the camera are their own. Players on the same map see each other, each other's companions and mounts, and the same monsters.

### Loading (`launcher.c`, `proxy.c`)

`rf4mp.exe` starts RF4S.exe suspended, reads the image base from the PEB (+0x10), finds the import descriptor named `emotedriver.dll` and overwrites that name with `rf4mpdriver.dll` (same length) in the new process only (`VirtualProtectEx` on the string, `WriteProcessMemory`), then resumes it. The loader maps `rf4mpdriver.dll`, whose 19 exports forward to the game's own `emotedriver.dll`; its `DllMain` runs `mp_init` before any game code, as the earlier in-place proxy did. No game file is replaced: RF4S.exe started directly is the unmodded game. `--game <folder>` points the launcher at another folder; `--ignore-version` sets `RF4MP_IGNORE_VERSION=1` for the game (§3 Version check) and is not passed on; other arguments go to RF4S.exe. `install.py` copies the two files and undoes the earlier in-place install (`emotedriver_orig.dll` renamed back).

## 2. Architecture

**Host-authoritative state sync.** Every PC runs its own game freely. Only the state that must agree is replicated:

- **The shared world** (flags, clock, weather, gold, storage, farm, NPCs, barn, requests, records) as memory-region deltas (`state_sync.c` + the catalogue `state_regions.h`, §5). The host is the single ordering point.
- **Each player's position, animation and held models**, shown as a puppet on the PCs whose player is on the same map (§7); their companions and mounts as companion puppets (§8).
- **Each guest's own character** (record, skills, items, optionally wallet), uploaded to the host, which keeps it in the per-slot sidecar `rf4_sNN_mp.sav` when it saves (§6).
- **Monsters per map:** one PC on a map (the map authority) simulates them; the others show mirrors (§10).
- **One-shot events:** a story or town-event scene runs on one PC at a time, arbitrated by the host with event tokens (§13).
- **Ground items** a player drops, throws or knocks loose: shown to the players on the same place, picked up by one of them, arbitrated by the host (§5 Ground items).

**You are slot 0 on your own PC.** Each player's character is the game's normal player (`g_playerActor[0]`, the global item pages, the global 100-byte record). Menus, HUD, camera, dialogue, tools, fishing, KO and map exits then work natively on that PC, with no input, page or camera swaps.

**Why not lockstep.** The first design ran one deterministic simulation on both PCs (input lockstep, guest booted as a replica of the host). It worked over loopback, but one simulation means both players are always on the same map, and any menu or event on one PC pauses both games. State sync removes both limits.

### Who owns what

| Owner | What |
|---|---|
| Host | the final value of every shared region; host-only regions (weather, daily seed, gossip topic, today's request NPC); the container lock table and every thrown-in deposit; the event-token table; the table of shared ground items and every pickup decision; the allocation pools (crop tiles, furniture registry); the maze-run decisions; shipping-bin processing; the daily world work (crop growth, barn day, farm-monster field work, weather field effects, debris roll); the morning after a night; saving the world and every guest's sidecar record; the session options |
| Map authority (any PC, per room or maze cell) | the monsters of that place: gates, waves, AI, HP, kills (§10) |
| Each PC | its own player on slot 0 and everything local to it: menus, HUD, camera, dialogue, the scenes it holds a token for, map loading, NPC positions and AI, monster drops and map-load items, effects, its own companions, puppets and mirrors of the others, its character model, the clock's seconds |
| Guest | its own character; the host persists it at its next save (the guest's save menu writes nothing; it uploads the character, §3 Saving) |

### Pieces

| File | Role |
|---|---|
| `proxy.c` | the proxy DLL (`emotedriver.dll`) that loads the mod |
| `mp.c` | session: config, hooks, join + storage redirect, payload apply/upload, sidecar glue, messages and relays, clock rule, shipping gate, nights, options, fault guards, local mode |
| `net.c` | game-independent UDP transport: reliable ordered + unreliable channels, fragmentation, up to 3 guests (§4) |
| `upnp.c` | UPnP IGD / NAT-PMP port forwarding for the host (§4) |
| `state_sync.c`, `state_regions.h` | snapshot/delta/apply engine and the shared-world catalogue (§5) |
| `world.c` | live refresh of map objects after synced writes, guest day-work gates, loaded actor records, town-event bit repair, host-arbitrated allocation (§5) |
| `puppet.c` | the other players' bodies, mount seating (§7) |
| `companions.c` | the other players' companions and mounts, barn monsters out with another player (§8) |
| `charmodel.c` | play as any character (§9) |
| `monsters.c` | shared monsters, maze floors, bosses (§10) |
| `grounditems.c` | shared ground items: sharing, copies, host-arbitrated pickup (§5) |
| `pvp.c` | friendly fire; the pair-handler patch the monsters share (§11) |
| `locks.c` | one player per shared box (§12) |
| `events.c` | story and one-shot event tokens (§13) |
| `sleep.c` | shared nights: the bed waits for the others (§3) |
| `options.c`, `overlay.cpp` | session/per-PC options and the F9 ImGui panel (§14) |
| `hud.cpp` | name tags, player list, toasts (§15) |
| `sidecar.c` | the `rf4_sNN_mp.sav` container (§6) |
| `savepack.c` | the save folder as one `M_SAVES` message; slot-file stamps (§3) |
| `scriptsync.c`, `sharedfiles.c`, `xpress.c` | the guest uses the host's scripts and shared files; XPRESS compression for both (§3) |
| `quickjoin.c` | guest quick join: Story Mode loads the host's slot (§3) |
| `fixes.c` | quality-of-life patches, every mode (§16) |

## 3. Session flow

**Config.** `rf4mp.ini` next to RF4S.exe, section `[mp]`: `mode` (`off` / `host` / `guest` / `local`), `host`, `port` (default 47774), `upnp` (host, default 1), `storage` (optional base folder instead of the game's save folder, for test copies), `share_folders` (host: `;`-separated folders under `Bundle` whose files the guests load, default `mods\archipelago`; §3 Shared files), `sync_every` (frames between delta messages, default 6), `guest_id` (generated once, 64-bit hex), `name` (§15), `model` (§9), `ignore_version` (§3 Version check), and the HUD keys (§15). `RF4MP_<KEY>` environment variables override the ini. `[options]` holds the options (§14), `[fixes]` the fixes (§16). Logs: `rf4mp_host.log` / `rf4mp_guest.log` / `rf4mp_local.log` / `rf4mp_solo.log`.

### Join

1. **Host.** At its first frame it opens UDP `port` (`net_host`), starts the port forwarding (`upnp_start`), and accepts guests at any time. `accept_guest` refuses a different `PROTO`, a different exe (PE `TimeDateStamp` and `SizeOfImage`), a different mod build (Version check, below), or a full session.
2. **Guest.** Every call of `MageEngine_GetStoragePath` (+0x254D90; 16 E8 sites: +0x24957D, +0x255AAC, +0x25641F, +0x2564ED, +0x25705F, +0x257152, +0x257A97, +0x257B5F, +0x258174, +0x25823D, +0x25AD5E, +0x25B23C, +0x25B4C3, +0x3C0FFD, +0x3E5D99, +0x3EBD0B) goes through `storage_path_hook`. The function decides the save folder on its first call (`SHGetFolderPathA(CSIDL_APPDATA)` + "/Rune Factory 4 Special") and caches it in the engine (+0x1F8, an `MFString`). After that first call returns, the mod reads the cached folder: it is where this PC's saves are (`s_realStorage`; the host packs its saves from it). A tool that patches the function itself is followed that way: an Archipelago client points it at its own save folder. With `storage` set, the folder is `<storage>\Rune Factory 4 Special` instead. The guest then connects (120 s timeout), applies the `M_OPTIONS` that arrives ahead of the saves, takes the `M_SHARELIST` (Shared files, below), receives `M_SAVES` (every `rf4_*.sav` of the host, sidecars included; 5 min timeout), deletes the old `rf4_*.sav` in `<game>\rf4mp\guest\Rune Factory 4 Special\`, writes the host's files there (each with the host's last-write time, so its stamp matches the host's file), copies its own `Settings.plist` in, waits for the shared files it asked for (5 min from the last message; messages for the game loop are kept, `mp_defer_event`), and replaces the cached folder and the caller's copy (`MFString_assign` +0x248110) with that folder, written as the game writes it (`MFPath_Join` +0x24B830 turns every backslash into `/`; the `data:/` mount is rooted at the cached string and must be a prefix of every `data:/` path joined onto it: with backslashes left in, the first build of this redirect made the boot read of `rf4_sys.sav` fail, and the title "formatted" the save data and crashed), so the guest lists and loads exactly the host's files; its own saves are never touched. The first 8 calls are logged with their call site and thread. If joining fails, the guest plays solo with its own saves. While it waits, a small always-on-top window (`joinwin.c`, its own thread, so it stays responsive) shows "Connecting to <host>:<port> ...", then "Connected - receiving the host's saves ..." and "... the host's files (N left) ..." with the elapsed seconds; its X button quits the game at once (nothing is loaded or saved yet). It closes before any refusal message box. Before 2026-10-21 the redirect hooked the `SHGetFolderPathA` import, which an Archipelago client's save-folder patch bypasses. Not verified in game.

   **Custom scripts** (`scriptsync.c`). The scripts are three archives the game preloads once (`Game_PreloadAllArchives` +0x84FC0) and keeps resident: rf3.mc (15209), its dialogue text rf3mc.<language> (15213) and em.bin (15207). The guest's three preload calls (+0x84FDF text, +0x84FEB rf3.mc, +0x85297 em.bin) go through `load_hook`: after the original loaded the guest's own copy, it sends `M_FILEREQ` {id, language, size, FNV-64 of its copy, FNV-64 of its cached copy} and waits (up to 3 min; the join window shows it; other network events are queued for the game loop, `mp_defer_event`). The host reads the same file the way the game would: for files without a language and for its own language through `MageEngine_OpenLocalizedResource` (+0x3C0EA0) on the archive's path (so Bundle/00_mods, loose files and the patch bundles count as for the game), for another language `Bundle/<base>.<language>` through `MFFileManager` vtable +0x200 (the path the game's lookup ends in), then `NX_FileSystem_GetFileSize` / `ReadAt` / `Close`. It answers `M_FILE`: SAME, CACHED, DATA (XPRESS Huffman via `RtlCompressBuffer` when smaller) or KEEP (could not read). The guest writes received files to `<game>\rf4mp\guest\files\<name>` and puts the bytes into the archive entry (`g_currentFileArchive` +0xE9E538 +24, entry 24 B, +0 data) in a buffer from the game's own `_aligned_malloc` (IAT +0x443648, the loader's size rule), before anything parses the file. em.bin's size is read from the file system, not the entry (`nsFileArchiveIndexGetFileSize` +0x241E40 at +0x1D5E2B, +0x1D5ECB, +0x1D645B in `CondScript_LoadSceneSpec*`), so those calls return the host's size. The F9 panel shows "Scripts: the host's" or which files are this PC's own. Not verified in game.
   **Shared files** (`sharedfiles.c`). Some tools write files that change the world into a folder under `Bundle`: an Archipelago seed puts its shuffled monster table (`rf3NpcParam.bin`), patched maps (`.rf4m`), texts and textures into `Bundle\mods\archipelago`, generated per seed with an unseeded RNG, so only the host has them (the scripts among them are covered above). On connect, before `M_SAVES`, the host walks its `share_folders` (files only, names starting with `.` skipped as the game's lister does, the first file of a name wins) and sends `M_SHARELIST` {u16 count, count × {char name[64], u32 size, u64 FNV-64}}; an empty list when it has none. The guest compares the list with its cache `<game>\rf4mp\guest\shared\`, deletes cached files the host no longer lists, and asks for the rest (`M_SHAREREQ` {u16 count, count × u16 index}); the host answers one `M_SHAREFILE` per file {u16 index, u8 comp, u32 size, u32 packed, u64 FNV-64} + data (XPRESS Huffman when smaller, `xpress.c`). A file whose hash does not match is not used. The host answers every requested index, one file per frame (`sharedfiles_host_tick`; a first-time guest of a seed asks for tens of megabytes), with `comp` = `SHARE_GONE` when it cannot send one, so the guest never waits for a file that will not come; it hashes a file again only when its size or last write changed. The guest refuses a file whose packed size exceeds the message, whose unpacked size exceeds 60 MB or differs from an unpacked one (it then uses its own). The join waits 5 minutes from the last message of the join itself (M_OPTIONS, M_SHARELIST, M_SHAREFILE, M_SAVES), not from any message (the host's vitals kept a stuck join alive); unreliable messages that arrive meanwhile are dropped, not deferred (they filled the 256-entry queue on a slow link). Known gap: a guest's own files in the same folder that the host does not list stay in its index (the game's dictionary has no named remove); a guest should not keep its own `Bundle\mods\archipelago` when joining a host. The F9 line counts the files actually put into the index. The guest's install is never written to: the files reach the game through the Bundle/** loose-file index. `MFFileSystemExtension_Standard` vslot 78 (+0x279C30) lists the mount's folder tree and fills its dictionary (this +0xB8, `MFDictionary_InsertCopiedKeyValuePair` +0x2554B0 (dict, path, bare name); a later equal key replaces an earlier one); the lookup (vslot 63, +0x2798A0) finds a requested file by its path or its bare name and opens the stored path. On a guest that joined, after the game's own build of the mount whose root (this +0x78) ends in `**`, the host's files are put in with their cache paths, so they replace Bundle/** files and the `.mbundle` files of the same name. Only bundlePatch1/2 mount ahead of Bundle/**, and they hold rf3.mc (covered by Custom scripts) and Chinese textures. The build is reached from `MFFileSystemExtension_Windows` vslot 78 (E8 at +0x26E999) and the Standard vtable slot (+0x453C10: the vtable +0x4539A0, slot 78). It runs lazily on the first lookup, after the join, and again when the resource scale changes. The host, solo play and a guest that did not join keep the game's index as it is. Names are matched case-sensitively, as by the game. The host shares its folder's files whether or not its own index uses them: an unpacked `bundleMain` folder sorts ahead of `mods` and wins on the host. The F9 panel shows "Files: the host's N shared files" or how many are this PC's own. Not verified in game.
3. **Host on connect:** `ss_peer_join`, the toast "Player N joined", then `M_OPTIONS`, then `M_SHARELIST`, then `M_SAVES`, then `M_HOSTSTATE`.
4. The guest presses Story Mode on its title: with the host in its world this loads the host's slot at once (Quick join, below). Otherwise the Story submenu opens and the guest picks the host's slot as in solo play.

### Version check (`version.c`, `build.bat`, `tools/make_release.py`)

Only identical mod builds connect. **Build id:** `build.bat` writes `build\buildid.h` (`MP_BUILD_ID`, `MP_BUILD_COMMIT`, `MP_BUILD_DIRTY`): the id is the first 16 hex digits of the git tree of HEAD with the working copy's `src\` and `build.bat` laid over it (`git read-tree HEAD` + `git add -A -- src build.bat` + `git write-tree` on a temporary index, so new untracked sources count). The same sources give the same id on every build and PC, so a rebuild of a commit connects to the release zip built from it. Label for people: the short commit, plus `+changes` when the tree differs from HEAD's. Without git the id is 0 at build time and the mod hashes its own DLL file at run time (64-bit FNV-1a; label `nogit-<8 hex>`), which the first log line says. The builds use `/Brepro` (the same sources and compiler give byte-identical files).

**Check.** The guest sends its id, label, name and `JF_IGNORE_VERSION` in `JoinBlob`; the host's `accept_guest` (after `PROTO` and the exe, which are always enforced) compares the ids. A mismatch is refused with `why` = `different mod version: host <h>, you <g>` (short labels: the commit, or `commit+<4 hex of the id>` with changes, so two dirty builds of one commit differ), the host logs it and toasts "<name> could not join: different mod version" (once per guest per 10 s; the guest resends its CONNECT), and the guest logs it and shows a message box (it is still before the game window, after the first `MageEngine_GetStoragePath`), then plays solo with its own saves. Every reply carries the host's id and label.

**Override.** `ignore_version=1` in `[mp]`, `RF4MP_IGNORE_VERSION=1`, or `rf4mp.exe --ignore-version` (sets the variable). Either side's override is enough: the host lets a mismatch through when it has the override or the guest's `JoinBlob` has `JF_IGNORE_VERSION`. Both sides then log and toast "Different mod versions (host X, you Y): playing anyway, expect problems" (the host names the guest instead of "you").

**Shown:** the first log line (`rf4mp build <label> (id <16 hex>, git sources | DLL file hash)`) and the F9 panel's status line ("... - build <label>"). **Releases:** `python tools/make_release.py` builds once, zips that exact `build\rf4mp.exe` + `build\rf4mpdriver.dll` + `release\*` into `..\releases\rf4mp-<date>-<commit>[-changes]-<8 hex id>.zip`, copies the zip to Documents (older `rf4mp-*.zip` there are removed) and installs the same two files into the game folder with `install.py` unless RF4S.exe is running. The bots (`tests/`) compile `version.c` with `build\buildid.h`, so they carry the id of the last `build.bat`; `BOT_BUILD=<hex>` makes `bot_guest` join as another build.

### Quick join (`quickjoin.c`, `savepack.c`)

**Host state.** Every 30 frames the host builds `M_HOSTSTATE` (in its world = loaded and arrived; the slot file it plays, −1 at the title or for a new game not saved yet; the bank; the stamp of `rf4_sNN.sav` = size + last-write FILETIME) and sends it to every connected guest when it differs from the last one sent, and to each guest on connect after `M_SAVES`. Loading, returning to the title and saving all show up as a change (a save rewrites the file, so its stamp changes once written; a mid-write stamp is followed by the final one).

**Guest copy.** A guest whose copy of that file is missing or has another stamp sends `M_SAVESREQ` (at most every 30 s, never while a world is loaded); the host answers with `M_SAVES` and `M_HOSTSTATE`. The guest writes a received folder only at the title (gsf 0x40000 up, no transition running: main work +8 bit 4 clear, no save task); one that arrives in the world waits in memory. After writing it re-reads `rf4_sys.sav` with `rf3BackupLoadJustInit(0)` (region 0 → `rf3BackupLoadSystemDataBuild`, the boot's own read), so the slot rows and the banks' current-slot words match the new files. The title reads `rf4_sys.sav` only at boot (`rf3LogoMain01`, when the buffer's magic is still 0); the load menu builds its rows from that buffer.

**Story Mode.** On a guest the title's Story Mode dispatch (`TitleMenu_Tick` +0x13EE33, `mov qword [rbx+0x380], 1`, the pending-screen write that opens the Story submenu, after the DECIDE sound and fade) calls `story_pressed` through a thunk instead. Ready (connected, host in its world with a saved slot, our copy's stamp equal to the host's): it sets the bank as the submenus' Continue does (Story: `g_saveConfigFlags &= ~0x40`; Newlywed bank: gsf `&= 0xFFEFFFF7`, `|= 0x40`), title work +0x388 = 1 (re-init on return), and fires `World_FireTrigger(qj_init)` in place of `Trigger_LoadMenu`. The transition fades out, unloads the title and spawns a task with that init, as for the load menu. `qj_init` does what `Trigger_LoadMenu` and `Menu_OpenSaveLoadMenu` do to the game (gsf `|= 0x100000`, which makes the transition leave title mode; NPC streaming controller work +0x30 `|= 8`; equipment page slot flags bit 30 cleared; gsf `|= 0x100008`) and sets its tick. The first tick calls `rf3BackupLoadJustInit(slot + 21)` through the same function as the `SaveLoadMenu_DispatchAction` call-site hook (the sidecar note runs; `rf3BackupLoadDataBuild` stores the bank's current-slot word and tail-jumps into the hooked `rf3BackupLoadDataApply`). Then, as the load menu's wait and `SaveLoadMenu_TickClose` do: `FadeTask_Init(1.0, 4, 0)`, main work +8 `|= 0x10`, wait for the fade (fade work +0x3C bit 2 = finished), clear main work byte +16 and end the task (+0x20 `|= 0x100`). The transition sees bit 0x10 and runs `Game_OnReturnFromCutsceneOrLoad_RelinkAndDispatch`, which (gsf 0x100000 + 0x8) puts the player at the saved place: the normal arrival, `M_LOADED` and the host's check follow. If the file does not load, the task opens the normal load menu (`Menu_OpenSaveLoadMenu(1)`) and a toast says to pick the slot. Not ready: Story Mode opens its submenu as usual, with a toast: "The host is not in a world yet", "The host has not saved its new game yet", "Getting the host's save..." (a request goes out) or "Not connected to the host". The host, solo and local modes are untouched (the patch is installed on a guest only); Newlywed Mode is not intercepted (Story Mode joins either bank). The F9 panel shows the same on a guest at the title: "Story Mode joins <host>'s world (slot N)" ("Newlywed slot N" for files 21..40).

Not reproduced from the load menu: its BGM switch, its 60-frame "Loading" text and `MageApplication` +0x199 (re-set every frame by `MiniMap_Tick`).

### Load

1. The slot-load hooks (`rf3BackupLoadJustInit` / `rf3BackupContinueJustInit` call sites) record the slot file (region 21..40 → file 1..20; +20 in the Newlywed bank, `g_saveConfigFlags` bit 0x40) and, on a guest, read this PC's record from the sidecar.
2. The save-apply hooks set "world loaded" (they pass `rf3BackupLoadDataApply`'s return value through: the load menu treats 0 as a corrupt slot and runs `SaveSlot_Clear` on its `rf4_sys.sav` listing). A thunk on the title boot task's init clears it. "World ready" = loaded and the first arrival finished (`GSF_ARRIVING` 0x800000 went 1 → 0).
3. When the world becomes ready (or unready), every PC runs `ss_reset` + `world_reset`; a guest sends `M_LOADED{slotFile}` (−1 at the title). The host marks it unsynced, resets its place key, frees its locks, event tokens and allocation reservations, returns the barn monsters it had out (§8), re-joins its snapshot and runs `host_check_sync`.
4. **Host check:** the guest must have loaded the slot file the host plays; otherwise the host sends `M_TEXT` "The host is playing another save file." and waits for the next `M_LOADED`. If it matches, `send_full`: first `M_PAYLOAD` with the newest copy of that guest's character the host holds in memory (if any), then `M_FULL{hasPayload, night}` + a full snapshot of every enabled region. The live world may be ahead of the file, so drop-in joins work.
5. **Guest on `M_FULL`:** puts its character on slot 0 (`guest_apply_self_now`: the host's in-memory copy, else the sidecar record, else "new"), applies the snapshot (`ss_apply_full`, the clock copied raw), runs `world_on_full_applied`, and is synced. A guest that is never synced applies its character anyway 300 frames after arriving.

### Play

Each frame, from the tick hook (before the game's tick): `track_arrival`, `hud_tick`, `charmodel_tick`, the F9 key, then the session frame, then `sleep_tick` and the Shift+F10 key. The session frame runs `pump_network`, `locks_tick`, `events_tick`, `apply_options`, `world_tick`, `host_morning` (host), sync checks, then:

- **Player state every frame**, unreliable: `M_PLAYER` (flags, slot file, 64-byte `PuppetState`). Guest → host; the host sends its own to every synced guest and relays each guest's to the other synced guests.
- **Companions every 2 frames**, unreliable: `M_COMPANIONS` (§8), routed like `M_PLAYER`.
- `puppet_tick`, `companions_tick`, friendly fire (`pvp_frame`: `pvp_tick`, outgoing hits and results), `monsters_tick`, `grounditems_tick` (§5 Ground items), then up to 4 `M_PLACE` messages from `monsters_place_poll` (§10), then `hud_frame` (`M_NAME` on change and every 300 frames, `M_VITALS` every 30 frames; §15).
- **Region deltas every `sync_every` frames** (6 = 100 ms), reliable, while the world is ready, someone is synced and no night is running: a guest sends `ss_collect`; the host sends `ss_collect_for_peer` to each synced guest. A guest whose engine reports `ss_need_full` (dropped data or a moved heap block) sends `M_LOADED` again and gets a fresh full snapshot.
- **Character upload:** a guest sends `M_PAYLOAD` every 600 frames (10 s) when its payload hash changed, and always when its save menu saves and on shutdown.
- **Shipping only on the host.** `ShippingBin_ProcessOvernight` is called at 8:00 from `Calendar_TimeAdvance` and from `Player_SleepInBed`. On a synced guest both calls return 0 and leave the bin alone; the host empties the bin and its gold and bin changes sync.
- **Saving.** The host's save (`rf3BackupSaveInit` call site +0x157A70) writes every known guest's latest payload into that slot's sidecar. A menu save is two `rf3BackupSaveInit` calls: kind slot+1 at +0x1580EA (`Save_UserSlot_Init`: the slot's row, occupancy bit and current-slot word, written to `rf4_sys.sav`) and kind slot+21 at +0x157A70 (the slot file). A guest whose save folder is the redirected copy skips both, so nothing is written there. With no save task, `g_saveTaskHandle` stays NULL and `SaveLoadMenu_TickAwaitSaveComplete` goes on at once to its "saved" text. The busy bit (+0xE15990 bit 4, set by the caller) and `g_saveSlotKind/Index` end as after a real save (`SaveTask_OnDestroy` restores the bit from the task's copy; the task saves and restores the slot globals around its write). Connected and synced, the guest uploads its payload, sends `M_SAVED` and shows "Your character was sent to the host: it is saved with the host's next save"; the host shows "<name> saved - save the game to keep their progress". Without the host: "Not saved: this is the host's world and the host is not connected". The sidecar is written only with the host's world save (an earlier write would let a guest's bag run ahead of the world's boxes). Around the host's call `charmodel_presave` / `charmodel_postsave` put the real outfit back into actor +488 (§9). Not done: a host option that lets a guest trigger a host save.

**Fault guards.** Each subsystem's per-frame call runs inside `GUARDED(name, call)` (`mp.c`): a structured exception is logged once ("FAULT in monsters: code C0000005 at RF4S.exe+offset (access …); monsters switched off") and that call site is skipped for the rest of the session, so a bug in one feature never takes the game down. Guarded: `locks`, `events`, `world`, `puppet`, `companions`, `pvp`, `monsters`, `grounditems`, `hud` (`hud_tick` and `hud_frame`, each its own guard), `charmodel`. The guard covers the per-frame call only; hooks the game calls (pair callback, script ops, target pick, post-tick wrappers, the ground-item pickup, drop and destroy hooks) are not guarded (the ground-item hooks pass everything through once `grounditems_tick` has stopped running), except the clip remap inside `charmodel.c`'s post-tick, which has its own `__try`.

**A host's new game.** A new game applies no save, so `load_apply_hook` never runs: `Game_BeginNewGame` (+0x88790) builds the world with `Game_NewGame_InitWorldData` (+0x88AA0), whose call at +0x888A3 goes through `new_game_hook`, which marks the world loaded with no slot file (−1) until its first save sets one. Before, a host playing a new game never counted as in a world, even after saving: its guests read "Waiting for the host to enter a world" and were never synced.

### Clock

The clock region is minute..year (calendar work +4..+23, `SS_MAX_LEX`: the later time wins). Seconds stay local. Each PC's clock runs while its own game runs it. The write hook `clock_write_hook` decides how a received later time is applied:

- **Full snapshot:** copied raw.
- **Same day, same hour:** the minutes are copied.
- **Same day, later hour:** this PC's clock is set to minute 59 of its current hour, so the game rolls the hour itself and fires the per-hour callbacks (NPC schedules, flag clears, 6:00 day work, 8:00 shipping); the next delta catches up.
- **Another day, on a guest:** copied raw (its daily work is skipped anyway, §5).
- **Another day, on the host:** applied with `Calendar_SetAbsoluteDateTimeAndAdvance` (flag 0x10 keeps the previous time), so every crossed hour fires its callbacks, 6:00 included; `world.c` then sends the new day to everyone.

### Nights

`sleep.c` replaces slot 204 of `g_sceneActionHandlerTable` (`Bed_TickSleepSequence`, op 204 SleepInBed). Every bed ends in that op. A cinematic sleep (argument ≠ 0) that has not started (scene ctx byte 161 = 0) waits inside the bed scene while others share the world: the PC sets `PF_IN_BED` in its player state, shows the toast "Waiting for everyone to go to bed (cancel to get up)" and asks `mp_all_in_bed()` every frame. Cancel (after letting go of it once) leaves the bed and ends the bed scene like "Stay up.": it sets the VM's `replay_cached` (vm +0x88), so the next step runs END (otherwise bank 1120 would run on into its morning greeting with no night). Story sleeps (argument 0) are never held. Both calls of `Player_SleepInBed` are wrapped with `mp_night_begin` / `mp_night_end`.

1. **`mp_all_in_bed`.** Host: with "sleep together" on, every synced guest is in bed (`PF_IN_BED` or `PF_NIGHT`); with it off, at once. Guest: the host's `PF_NIGHT` is up.
2. **`mp_night_begin`** (only while others share the world). Host: `s_inNight`, `PF_NIGHT` up, and it records which guests were in bed; a host story sleep is a night like any other. Guest for which `mp_all_in_bed()` is false (a story sleep, or the host's night has not started): a **lone night** (below). Otherwise the guest sets `s_inNight` and `PF_NIGHT`.
3. While a night runs, deltas stop on every PC and received `M_DELTA` is dropped. A guest holds back an `M_FULL` that arrives before its own night has finished.
4. **`mp_night_end`.** Host: the morning is pending. Guest: its night is done; held messages are released.
5. **`host_morning`.** Once every guest that was in bed reports `PF_NIGHT` (or after 600 frames), the host increments the night counter, clears its flags, `ss_rebaseline()`, and sends every synced guest a full snapshot. A full snapshot is absolute: it replaces whatever the guests' own nights computed, RNG differences included. The guest clears `PF_IN_BED | PF_NIGHT` when it applies it.

**Lone guest night** (a story sleep only the guest takes): the night runs locally, then the guest drops its sync and sends `M_LOADED`; the host's world comes back as a full snapshot.

**Day change during play** (staying up past 6:00, a scripted skip, a guest's later day reaching the host): `world.c` notices the host's `Day_OnAdvance` from the play site and calls `mp_host_day_advanced()` 30 frames later. Unless a night or a morning is pending, the host rebaselines and sends every synced guest a full snapshot.

### Leave

- **Shift+F10** (any PC with the network up): `net_shutdown`, puppets, mirrors and companion puppets dropped, `locks_reset`, `events_reset`, `grounditems_session_end` (other players' ground items removed here, this player's own stay as plain items), the HUD's players forgotten, the toast "You left the session", peers cleared; the game continues solo from the current state.
- **Disconnect** (BYE or 30 s of silence). Host: the guest's snapshot, locks, event tokens and allocation reservations are freed, the barn monsters it had out go home (`companions_return_monsters`), its puppet and companion puppets are removed, `monsters_forget_player` lets its map's mirrors adopt at once, its shared ground items on the place it was on are removed everywhere (`grounditems_player_left`; its PC keeps them), and the toast "<name> left". Guest, when the host leaves: `locks_reset`, `events_reset`, `grounditems_session_end`, unsynced, the toast "The host left the session", and, when the host's world is loaded, back to the title the way script op 697 (`Script_VMOp_BeginReturnToTitleViaAppRelaunch` +0x2201A0) does it without its save: `g_appLaunchMode` (+0xE70484) = 2 and `g_gameMainTask` work +8 |= 2, on the first frame no fade runs (`guest_leave_world_tick`). The status line says "The host left - disconnected". Saves stay on the host; the guest's progress since the host's last save is lost.
- Back at the title: `puppet_world_unloading`, `monsters_world_unloading`, `companions_world_unloading`, `locks_reset`, `events_reset`, `grounditems_reset`, `ss_reset`, `world_reset`, every peer unsynced.

### Local mode

`mode=local`: one game, no network. This PC's state comes back as puppet 1, 30 frames late and 32 units to the right (`puppet_local_echo`), named "Echo" in the HUD with this PC's vitals; its companions are echoed the same way (`companions_local_echo`). Friendly-fire hits on the echo come back to this PC. With `RF4MP_MON_ECHO` set, this PC is the monster authority and also mirrors its own stream 48 units to the right (§10). Region deltas are collected every `sync_every` frames and only logged (with `RF4MP_TRACE`). Locks and events run with their test knobs (§17).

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

### Session messages (`PROTO` 19)

The first byte of every message is its type. All little-endian, packed. Types 1..15, 23, 25 and 26 are in `proto.h`, 16..19 in `locks.h`, 20..22 in `events.h`, 24 in `world.h`, 27 in `grounditems.h`, 30 `M_CHESTS` in `chests.c` (§5 Chests and crates), 31 `M_EMOTE` in `emotes.h` (§15), 36 `M_CHAT` in `chat.h` (§15), 28..29 in `scriptsync.h` (`M_FILEREQ` g->h, `M_FILE` h->g: custom scripts, §3), 32..34 in `sharedfiles.h` (`M_SHARELIST` h->g, `M_SHAREREQ` g->h, `M_SHAREFILE` h->g: shared files, §3). On the host, `from` is replaced by the actual sender before a relay; a relay goes to the synced guests other than the sender.

| Message | Direction | Channel | Body after the type byte |
|---|---|---|---|
| `JoinBlob` (CONNECT blob, 69 bytes) | g→h | — | u32 proto, u32 exe_stamp, u32 exe_size, u64 guest_id, u64 build (§3 Version check), u8 flags (0x01 `JF_IGNORE_VERSION`), char label[16], char name[24] (UTF-8) |
| `JoinReply` (ACCEPT/REJECT blob, 94 bytes) | h→g | — | u32 proto, u8 accepted, u8 you (peer id), char why[64], u64 build (the host's), char label[16] |
| `M_SAVES` 1 | h→g | rel | u32 count, count × {char name[48], u32 size, u64 last-write FILETIME}, then the files' data (≤ 16 MB; `savepack.c`); on connect and on `M_SAVESREQ` |
| `M_PLAYER` 2 | both (host relays) | unrel | u8 from, u8 flags (`PF_IN_WORLD` 1, `PF_IN_BED` 2, `PF_NIGHT` 4), i16 slot_file, `PuppetState` (64 B v4, §7) |
| `M_LOADED` 3 | g→h | rel | i16 slot_file (−1 = title); also "send me a full snapshot" |
| `M_DELTA` 4 | both | rel | a state-sync delta (§5) |
| `M_FULL` 5 | h→g | rel | u8 has_payload, u32 night, then a state-sync full snapshot |
| `M_PAYLOAD` 6 | both | rel | u64 guest_id, `GuestPayload` v4 (3,340 B, §6) |
| `M_TEXT` 7 | h→g | rel | text; the guest logs it and drops its sync |
| `M_OPTIONS` 8 | h→g | rel | u32 session option bits (bit = option id, §14); on connect (applied inside the join loop) and on every change |
| `M_PVP_HIT` 9 | attacker→victim (via host) | rel | u8 from, u8 to, `PvpHit` (80 B, §11) |
| `M_PVP_RESULT` 10 | victim→attacker (via host) | rel | u8 from, u8 to, `PvpResult` (12 B) |
| `M_NAME` 11 | both (host relays) | rel | u8 from, char name[24] (UTF-8, NUL-terminated); on change and every 300 frames; the host also re-sends every guest's name to the others (§15) |
| `M_VITALS` 12 | both (host relays) | unrel | u8 from, u16 room (0xFFFF = no world), i32 hp, hp_max, rp, rp_max, u8 in_field, u8 reserved[3]; every 30 frames |
| `M_MONSTER` 13 | both (host relays to the guests whose room is the header's room) | per kind (below) | `MonMsgHdr` rest (u8 kind, u8 from, u8 to, u16 room, u8 count, u8 version 3, u32 place) + the kind's body (§10) |
| `M_COMPANIONS` 14 | both (host relays) | unrel | u8 from, u16 seq, u16 map, u8 count, u8 version (1), count × `CompState` (56 B, §8); every 2 frames, count 0 included |
| `M_PLACE` 15 | both (host relays to every synced guest) | rel | `MsgPlace` (40 B): u8 from, u16 room, u32 place, `MonMazeRun` (28 B, §10), u16 `in_mode` + u16 `in_run` (the run the sender is on); the receiver stores the place for its same-map test |
| `M_LOCK` 16 | g→h | rel | u8 seq, u8 op (0 release, 1 acquire all, 2 acquire any), u16 mask |
| `M_LOCKREPLY` 17 | h→g | rel | u8 seq, u16 mask, u16 granted (0 = refused) |
| `M_DEPOSIT` 18 | g→h | rel | u8 container (page index), u8 item[28] |
| `M_DEPOSITBACK` 19 | h→g | rel | same: the part that did not fit |
| `M_EVENT` 20 | g→h | rel | u8 seq, u8 op (1 acquire, 0 release), u32 key, u32 id (§13) |
| `M_EVENTREPLY` 21 | h→g | rel | u8 seq, u8 granted, u8 holder, u32 key |
| `M_EVENTNOTE` 22 | h→others | rel | u8 op (1 busy, 0 free), u8 player, u32 key, u32 id |
| `M_SAVED` 23 | g→h | rel | none: the guest used its save menu (its `M_PAYLOAD` went just before) |
| `M_HOSTSTATE` 25 | h→g | rel | u8 in_world, i16 slot_file (1..40, −1 none), u8 bank (Newlywed), u32 file size, u64 file last-write FILETIME; on connect and on change (§3 Quick join) |
| `M_SAVESREQ` 26 | g→h | rel | none: my copy of your slot file is older; the host sends `M_SAVES` and `M_HOSTSTATE` |
| `M_WALLOC` 24 | g→h (`WA_REQ` 1), h→g (`WA_GRANT` 2) | rel | u8 op, u8 seq, u8 pool (0..8 crop field, 9 registry), u8 want, u8 n, u8 idx[12] (§5) |
| `M_GROUND` 27 | both (host arbitrates and relays) | rel | `MsgGround` (56 B): u8 kind, u8 from, u8 arg, u16 room, u16 ver (1), u32 place, u32 serial, u8 owner, u8 reserved[3], i32 x, y, u8 item[28] (kinds below, §5 Ground items) |

**Ground-item kinds** (`M_GROUND`, `MsgGround.kind`; an item's network id is (owner player, serial)):

| Kind | Direction | Meaning |
|---|---|---|
| `GI_ENTER` 1 | g→h, h→g | guest: I am settled on (room, place); the host answers with a `GI_SPAWN` for every live item there, then `GI_ENTER` back as the end of the list (copies the list did not name are removed) |
| `GI_SPAWN` 2 | owner→h→players on the place | a shared item at (x, y) with its record; also every listed item after `GI_ENTER`, and a guest's own items again after each of its `GI_ENTER` |
| `GI_CLAIM` 3 | g→h | may I pick up this item? |
| `GI_GRANT` 4 | h→g | arg 1 granted, 2 refused (someone holds a grant), 0 refused (gone) |
| `GI_TAKEN` 5 | g→h | picked up; the host removes it everywhere else |
| `GI_RELEASE` 6 | g→h | granted but not picked up (the player moved on); free again |
| `GI_GONE` 7 | g→h | my copy vanished on its own (expiry, water, a barn monster); removed everywhere |
| `GI_DESPAWN` 8 | h→g | remove your copy; arg 1 taken, 2 gone, 3 its owner left, 4 the table is full (to the owner only: keep it as a plain item) |

**Monster kinds** (`M_MONSTER`, `MonMsgHdr.kind`, all bodies follow the 12-byte header; `to` = 0xFF for everyone on the place):

| Kind | Direction | Channel | Body |
|---|---|---|---|
| `MK_STATES` 1 | authority → place | unrel every 2 ticks while another player is there; rel once at a handoff | u32 authority tick, u32 epoch, count × `MonState` (48 B) |
| `MK_EVENT` 2 | authority → place | rel | `MonEvent` (16 B): id, gen, kind (1 KILL, 2 DESPAWN), killer, char, x, y |
| `MK_HIT` 3 | mirror PC → authority | rel | `MonHit` (80 B, an AttackInfo) |
| `MK_ATTACK` 4 | authority → victim | rel | `MonHit` |
| `MK_RESULT` 5 | authority → attacker | rel | `MonResult` (12 B): id, gen, flags (applied, killed, dropped), damage, serial |
| `MK_PRESENCE` 6 | every PC → its room | unrel every 15 ticks and on a flag change; a "bye" (flags 0) for the room an authority leaves | `MonPresence` (8 B): flags (paused, away, auth, spawned), stream, cell |
| `MK_GATES` 7 | authority → place | unrel every 30 ticks; rel once at a handoff | u32 epoch, count × `MonGate` (120 B) |
| `MK_HANDOFF` 8 | authority → successor | rel | `MonHandoff` (8 B): u32 epoch, u8 flags |
| `MK_TAME` 9 | mirror PC → authority | rel | `MonTame` (12 B): id, gen, kind (1 item, 2 pet), item level, item, giver level |
| `MK_TAME_RESULT` 10 | authority → giver | rel | `MonTameResult` (8 B): id, gen, i16 roll |

The host relays `MK_STATES`, `MK_PRESENCE` and `MK_GATES` unreliably and every other kind reliably (by kind, so a guest authority's reliable handoff copies travel the second hop unreliably). Its own monster messages go to the synced guests on the header's room whose player state is under 2 s old (`mp_monster_send`). Receivers drop messages of another room or place, and messages addressed to someone else.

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

**Per-PC bits in a shared region:** `ss_region_t` can mark bits as this PC's own: `ign_period` plus either `ign_off`/`ign_mask` (one byte per period) or `ign_pat` (a mask per byte of the period). They read as 0 when collecting and are never overwritten when applying. `monster_table` (`k_monsterTableOwn`, per 36-byte record): +22..+23 location code (`FarmMonster_AdvanceLocationCodeWaypoint` via `FarmMonster_WalkBarnWaypointsTowardField` +0x17FB50), +26..+29 x/y (`MonsterFarm_TickMonsterSlot` +0x1E4A10 copies the barn actor's position), +32 0x70 work state, +32 0x80 "an actor exists here" (`FarmMonsterMng_Tick` +0x1E4540; so a second player entering a barn sees the monsters there), +34 0x01 (flags 0x10000, "out working today"; `FarmMonster_TickFarmWorkStateMachine` +0x17F8F0), and the party bits: +33 0x01 (0x100 in a party), +33 0x08 (0x800 "spawn as a companion": `FarmMonsterMng_Tick` on every PC that sees it spawns the monster into its own party via `Companion_AddOrSyncWithMarriageTrigger`, so shared it put the host's companions into every guest's party) and +34 0x10 (0x100000 spawn at the saved x/y, read with 0x800). After a guest applies the host's save (`load_apply_hook`) it clears 0x100 / 0x800 / 0x100000 in its copy: the save's companions are the host's. Everything else stays shared: name, species, home room, affinity, 0x200/0x400 work orders, 0x1000 used, 0x20000 seeded, 0x40000 plant. Each PC's roster walks its own copies; tiles, bin and gold come from the host's roster (Day processing). `sys_flags` uses `k_sysFlagsOwn` (System file, below).

**Traffic log.** Per region the engine counts runs sent, runs applied and host conflicts (`ss_region_traffic`). While someone shares the world, every PC logs "world traffic, last minute (runs out/in)" with each region that moved, so churn shows as a region that is in every line.

**Heap regions** (game flags, clock, weather, item pages, farm tiles/soil/objects, search spots, villager records, barn names/fodder) are re-resolved on every collect; a NULL base is skipped. A changed block pointer counts as a re-created object: a guest re-baselines that block and asks for a full snapshot.

### Catalogue (`state_regions.h`: 62 regions, 137,130 bytes; full snapshot bound 140,448 bytes)

Built from the save serializer: `rf3BackupSaveDataBuild` (+0x7D6F0) reads every live source below; `rf3BackupLoadDataApply` (+0x7F770), `Save_DeserializeInventory` (+0x7F1E0) and `MonsterFarm_RestoreFromSaveData` (+0x1E2F10) write them back. Some fields are kept by the game in the save buffer itself ("in place": the live address is the save-buffer address; `rf3BackupContinueJustInit` +0x81010 restores them raw).

**Flags, clock, weather**

| Region | Location | Bytes | Rule | Notes |
|---|---|---|---|---|
| game_flags | `*(+0xE9E4B0) +16` | 832 | BITS | `g_gameFlagsBuffer` → `{u32 0x1000, u32 0xA00, ptr = block+16}` + FLG_/REG_ bits; allocated by `ScriptTask_FirstTimeInit` (+0x1EE440); file +0x1E8C4. `Calendar_TimeAdvance` clears ranges and REG_ fields are multi-bit, so not OR. NULLed by `Game_OnSceneUnload_TeardownNpcAiAndSceneState`; the alias `g_gameFlagsBuffer_dynamicHeader` (+0xE3CB60) is not cleared and not used. | Zone-2 flag 99 (byte 524, 0x08) is per PC: every boss / arena entry sets it, leave and defeat scenes clear it, and 33 maps' barriers (MOBJ type 48, f13 = 99) stand while it is set, so shared it raised one player's fight barriers in the other players' rooms. While a session runs, `log_zone2_changes` logs every zone-2 bit that changed here (every 30 frames, with whether a scene runs).
| clock | `*(*(+0xE96008) +0xB0) +4` | 20 | LEX, CUSTOM | `g_calendarTask` ("time_task", work 0x148 B, spawned at +0x82EBB): +4 minute, +8 hour, +12 day 1..30, +16 season 0..3, +20 year (+0 seconds Q12 stay local); file +0x08 |
| weather_pack | `*(+0xE96010) +0x38` | 4 | HW, HO | code/roll/pct/streak bits |
| weather_state | `*(+0xE96010) +0x40` | 20 | HW, HO | +0x44 roll, +0x48 pct, +0x4C streak, +0x50 runey countdown |
| weather_code | `*(+0xE96010) +0x70` | 8 | HW, HO | code copy +0x70, code +0x74 |
| weather_storm / weather_heavy | `*(+0xE96010) +0x778` / `+0x781` | 4 / 1 | HW, HO | storm dword, heavy-storm byte |
| daily_seed | +0xE94F98 | 4 | HW, HO | `g_calendarDailyRandomSeed`, file +0x20698; also keys the maze runs (§10) |

**Wallet and storage**

| Region | Location | Bytes | Rule | Notes |
|---|---|---|---|---|
| gold | +0xE94FA0 | 4 | SUM u32, clamp 0 | file +0x4C; option "shared gold" (§14) |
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
| npc_6, npc_friendship, npc_26, npc_daily, npc_56, npc_outings, npc_220, npc_gift_bits, npc_cards | `*(*(+0xE9C490) + 8·id)`, id 1..23, `NpcFriendshipEntry_t` (272 B) | 23 × 38 | HW; BITS for +52, +249, +252 | fields +6 (2), +12..+19 (friendship u32, line cursor, +17, +18), +26 (1), +52 daily bits (talked, gift today, dating, date state), +56..+58, +214 outing counter, +220..+233, +249 first-gift bits, +252 cards. Serializer loop at +0x7E620; the synced fields are exactly the ones it saves (+27 is runtime and not synced; +188/+192/+196 are saved but local). |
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
| monster_table | +0xE98FB0 | 7,200 | HW; per-PC bytes `k_monsterTableOwn` | `g_MonsterFarmTable`, 200 × 36 B (file +0x1BDB0) |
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

**System file (`rf4_sys.sav`)**

| Region | Location | Bytes | Rule | Notes |
|---|---|---|---|---|
| sys_flags | +0xE704B0 (system buffer +0x10..+0x23) | 20 | BITS, per-PC `k_sysFlagsOwn` | +0x10 `g_saveConfigFlags`: shared bits 0..5 (bit 0 game cleared, gates Extra Orders; 1 married once; 2/3 marriage kind; 4/5 script bits) and 9 (all Newlywed spouses unlocked); per PC: bit 6 (save bank), bit 10 (voice language), unused bits. +0x14/+0x16 current slot per bank: per PC. +0x18 script system flags 0..26: per PC (no writer in the exe). +0x1C spouse-cleared bits (`Script_VMOp_MarkSpouseCleared`): shared. +0x20 NPC presence (`ScriptVMOp275`): shared. The host's next slot save writes them into its `rf4_sys.sav`. |
| difficulty | `g_globalGameStateFlags` +0xE94F6C | 4 | BITS, per-PC `k_gsfOwn` (all but 0xC000) | 0x4000 Easy, 0x8000 Hard, neither Normal, written by `Script_VMOp_SetDifficultyMode` (op 621, +0x21CFF0: Forte's dialog, the castle basement); Hell = Hard + game flag 3005 (game_flags). Read for monster bonus levels, level-up gains, lethal status damage, Easy's faint rule; saved in the slot header. One player's choice is everyone's (2026-10-21; before, each PC kept its own and a guest's was lost at its next join) |

Not synced: slot occupancy, slot rows (`g_saveSlotMetadata` +0xE70990), spouse arrays (system buffer +0x30/+0x90) and names (+0x1E90), written from the saving PC's live state by `Save_UserSlot_Init` (a guest no longer saves). Rune Medals (+0xE704CC, ticker +0xE704C8, `RuneMedal_PassiveTick` from `Calendar_FastForwardForSleep`) are each player's own, carried in payload v4 (§6); a new guest starts at 0, because a copy of the host's medals would convert into shared gold (`Currency_ConvertMedalsToGold`, op 675). Achievements: the in-game record is game flags (`GameFlags_WritePacked_OrAchievement` → `GameFlags_WriteField`, shared); the Steam unlock (`Achievement_SetCount`) happens on the PC that runs the write.

### Live refresh (`world.c`)

The write hook sees the old and new bytes of the `SSF_CUSTOM` regions, records what changed and lets the engine write; `world_tick` then does per changed element what the game's own code does after the same change.

- **crop_tiles** (up to 24 per frame, any field). Tile +24 soil pointer, +32 sprite, +40 archive id, +42..+46 flags/radius/stage/overlay, +47 field index, +56 hit link are runtime. Kind 0 → `FarmTile_DestroyAndClear`; else +47 = field, release the sprite if kind or place changed on the displayed field, `Crop_FinalizeTickResolve` (also for fields not on display), then on the displayed field `MapEntity_RecomputeTileLink` (with the fade-in, `sprite +964`) when sprite or hit link are missing, else `Crop_FinalizeWriteState`. Rocks, stumps, weeds, branches and ore are tile kinds 1..37 and take the same path.
- **field_objects.** 512 u16 records: bit 0 used, bits 1..10 room, bits 11..15 hits left; used with a value below 0x800 = destroyed today. Dynamic tiles at map work +224 (count +9, ≤ 32) point at their record through tile +16. For a changed record a live tile points at: destroyed → `FarmTile_DestroyAndClear`; fewer hits → lower tile +8; a room mismatch → detach (`+16 = NULL`, logged). Picking an object writes its record only while the record is used (`*rec &= 0x7FF` at +0x189D78 in `Tile_ResolvePickupAndAwardItem_FishingAndGeneric`; an unused record sends the pick down the farm-crop path and writes nothing), so after the daily reset (`Crop_AdvanceAllTilesForSleep` ends with a memset of all 512 records) the objects still on display would never sync again until the map reloads. **Forage rebuild:** in a session, the forage objects of the map on display are built again from the records, as a map load does: after every full snapshot a guest applies (join, resync, the host's morning, a day change), and on any PC when a live object's record has lost its used bit (checked every 30 frames: the host's own 6:00 reset during play) or a changed record arrives cleared. The rebuild does what `Scene_RebuildFarmTileDisplay` (+0x187FC0) does to the dynamic tiles (`FarmTile_QueueSpriteForDeferredRelease` on each, map work +9/+10/+11 = 0), then hands every MOBJ record of the map task's work (+652 count, +280 pointers, 64-byte copies) with a type below 9 to `Map_HandleSpecialTriggerEntity` through the room-hashed allocation (Allocation), exactly like `Map_SpawnAllEntities` (+0x13FE70). Only that function fills the dynamic tiles; its rolls use the daily seed and restore `g_mmixRandomState`, so every PC builds the same objects from the same records: a picked one stays away, a new day brings all of them back. Not on maze floors (442..453, `Dungeon_PopulateRoomDoorsAndPortals` places more) and not during a scene; forage spawned by a script (+0x21406E) is not rebuilt until the map loads again.
- **entity_registry.** `dword0 = item<<16 | 0x8000 active | room`, `dword1 = y<<16 | x`. The visual is a `"furniture"` actor (task name string +0x4E5528, child of `g_gameMainTask`, actor +560 slot, +8 item+2048, +88/+92 Q12 place) whose tick rewrites the record every frame. While the map is settled (below), per changed slot: skip the slot the local player carries; remove extra or stale visuals (dirt clouds + `Task_MarkForDestruction`); spawn one with `TileObject_SpawnFurnitureVisualTask` for an active record in this room (room = `g_currentRoomId`, or none while `g_inputSuppressedFlag` +0xE94FD3 or main-task work +8 bit 1 is set); move it when x/y differ.
- **npc_bonus / monster_bonus.** A loaded actor carries its record in stats+416 (`Equipment_ApplyBonuses` at spawn) and writes it back on despawn (`Save_SerializePlayerEquipment`, called by `Task_MarkForDestruction`, saves and `Sleep_RestPlayerAndVillagers`), which would clobber a newer synced record. So when a record changes and its actor is loaded here, it is pushed into the actor: stats+416..+515 = record, stats+0 = HP, stats+4 = RP << 12, then `Actor_RecomputeStats` (+0xB0180, 12 bytes checked) rebuilds the derived stats as the game does after a level-up: `Actor_LoadBaseStatsFromTemplate` copies the record's base values (stats+420.. → stats+8..), adds the tamed-monster level bonuses (farm slot +486) and the NPC equipment, and keeps HP/RP; HP and RP are then clamped to the new maxima. Villager id 1..26: `*(*(+0xE9C490) + 8·id) +64`; monster slot: the 11 actors at `*(+0xE9ABE0) +256+8j → +0` and party actors 1..2 with `+486 == slot`.
- **Settled map** = map task, map tiles, no `GSF_FADE` / `GSF_ARRIVING`, and main-task work +16 = 0. `MapTransition_TickFadeOutWait2_SpawnChildAndFadeIn` (+0x87AA0) clears `GSF_FADE`, sets work +16 = 1 and spawns the next scene; `MapTransition_TickChildWait_RecreateFadeAndContinue` (+0x87B60) waits for +16 = 0 and sets `GSF_FADE` again. In between, neither flag is up while the next map or screen loads (a box screen too, so map objects wait until it closes). If +16 stays set for 30 s in the field, it is ignored (logged once). Verified safe: `MapEntity_RecomputeTileLink` only creates a missing sprite or hit link (no duplicates); `FarmTile_QueueSpriteForDeferredRelease` nulls +32/+56 and queues into a 2,048-entry ring that `RenderResource_DrainDeferredReleaseRings` empties one frame later, every frame, which 24 tiles per frame cannot fill.
- **Town-event bit.** Invariant: request word bit 0x4 ⇔ `REG_SUBEV_NOW` (game-flags bit 162, width 9) ≠ 0 (set by op 536, cleared by op 549). On the host, after a session was seen, every 30 frames with no local scene: if the invariant failed for 180 frames, set or clear 0x4 to match and log it. `request_word` being BITS already avoids most losses.

### Chests and crates (`chests.c`)

A map chest (MOBJ type 44, `Actor_InitFlagGatedTreasure` +0x14B130) and a breakable crate (type 53, `MapEntity_SpawnTreasure` +0x14B680) are char 143 with their MOBJ f13 (a zone-2 game flag) at stats +320. No chest or crate stays on screen opened: opening a chest (`WorldObject_OnBreakDropLoot` +0x1662C0: puff, the four drops of row f8 of +0x9EFA60, the flag, the f10 scene 1024 + f10, destroy) or breaking a thrown crate (`Actor_OnDefeatedCleanup` +0xA8E00, chars 141..143: its drops, the flag, destroy) removes it, and at room load an object whose flag is set is destroyed before it shows. Hidden reward chests (f9 ≠ 0) poll flag f13 + f9 every frame (`Actor_TickTreasureSparkleAndOpen` +0x14B450) and appear by themselves once it arrives. The flags are shared, so only an object already on screen needed handling:

- `g_mapObjTypeInitTable` (+0x4CF530, 8 B per MOBJ type) slots 44 and 53 are wrapped: each chest and crate that spawns is remembered with its flag, its task's destroy pointer wrapped so a freed actor is forgotten.
- Every 6 frames while a session runs, a remembered object whose flag is now set is removed as at room load (`Task_MarkForDestruction` +0xA17A0), unless this PC's player carries it (+0x108), with what the opener's game shows: the puff (`Action_TriggerAttacker(g_gameMainTask, 0x26, payload)` +0xB55B0, payload x/y at +0, depth at +8, scale 1.5 at +40, as `WorldObject_OnBreakDropLoot`) and the open sound 0x10000E7 or the crate's break sound 0x10000D2 (`Sfx_PlayAtWorldPos` +0xA4770). Maze chests removed for another player's opening get the same.
- The loot reaches the other players as shared ground items (§5 Ground items): the chest drops (+0x16652C, +0x16670C) were shared already; the thrown crate's drop in `Actor_OnDefeatedCleanup` (+0xA96FF, chars 141..143 only) is now a shared drop site too.
- The interaction call (+0x1669DC in `Player_TickFieldInteraction`) goes through `open_hook`: a chest or crate whose flag is already set is removed instead of opened or picked up, so its loot never drops twice.

- **A crate another player carries.** Picking a crate up (this PC's player +0x108 = a remembered crate) sends `M_CHESTS` kind 2 with its flag; every other PC on the room takes its own copy out of play (task tick parked on a no-op, post-tick = `Actor_SyncSceneNodeTransformAndAnim` +0xA0F60 only, so it has no volumes and cannot be picked up there) and keeps it in the carrier's hands, placed as the game's own carry draws a crate (`CarriedItem_TickSpriteFollowCarrier` +0xEC520): actor x/y/depth = the puppet's, z 0, and after the node sync the node +80/+84/+88 = the mean of the puppet's bone signal slot (+0x250) floats +100..+108 and +52..+60, y 8 lower. A puppet without a slot gets the old estimate, height −(puppet +0xAC / 2 + 6) units, which drew the crate low, inside the character. **Thrown.** Once the crate leaves the carrier's hands, the carrier's PC follows it every frame: every 2nd frame of the flight it sends kind 4 (unreliable; c[0] = {flag, x, y}, c[1] = {0, z, depth}, whole units), and the other PCs draw their parked copy there (only a copy parked by the pickup, kind 2, reliable: a flight message that arrives after the landing, kind 3, must not park the crate again, frozen in the air). When it lies still for 6 frames (or after 300) the carrier sends kind 3 (put down there); if it breaks, its flag removes it everywhere with the puff, as before. Only the carrier's crate flies, lands and breaks, so its loot is rolled once. Not verified in game. Setting it down whole sends kind 3 with x/y: the copy goes back in play there. Thrown and broken, its flag removes it with the puff as above. The puppet going away, a room change or the session ending put the copy back in play where it was. The game's carry tick (`Actor_TickHeldItem_FollowOrThrowOrDrop` +0xEBD90) is not used on a puppet: its slip and carrier-busy paths call `Player_DecrementItemStackAfterUse` on this PC's item pages.

Limits: two players opening the same chest inside one sync window (well under a second) both get its loot; a crate carried when the other player breaks its copy can still be thrown for a second roll (crate items are rolled per PC); a thrown crate stays above the thrower's puppet until it breaks. Not verified in game.

**Maze chests.** On maps 442..453 a type-6 cell spawns 1..9 chests (`ProcDungeon_SpawnRoomContentsByCellType` +0x1E6EE0: char 141 Treasure Chest 7/8 or 142 Pretty Chest, about 1/16 a mimic 104/105) with `Actor_SpawnFromSpawnDescriptor` (+0x1E9360, descriptor {parent `g_gameMainTask`, 0, u16 char, u8 1, u16 x, u16 y in units}) into the gate manager's kill list. They have no flag; their loot (1..4 items, `Shop_RollByCategory_Fallback` +0x97FD0 / `Shop_RollItemFromRandomCategory` +0x98060) is rolled when opened. The cell spawns on the place authority only (§10 Cells), so the other players had no chests. `M_CHESTS` (30, relayed like `M_MONSTER` to the players on that room; {u8 type, kind, from, n, u16 room, pad, u32 place} + n × {u16 char, i16 x, i16 y}):

- **kind 0, the list:** the authority sends the place's chests (its kill-list chests 141/142 and any copies it holds after an adoption, minus the ones opened) when the list changes (reliable) and every 60 frames (unreliable).
- **Mirror:** with a list under 3 s old from its stream source, it spawns a real chest of its own for each listed one it lacks, the way the cell does (facing +156/+158 = 0; not in the kill list, destroy wrapped), and removes the copies the list no longer has. It opens them like any chest: its loot is rolled here, for the opener.
- **kind 1, opened:** whoever opens a maze chest (`open_hook`, after the original ran and destroyed it) tells the room; every PC removes its chest with that char and position (a copy or a kill-list chest) and keeps it in the place's opened set, so a stale list never brings it back.
- A place change clears the lists (left-over copies are removed); mimics stay shared monsters (§10).

Limits as for map chests: two players opening the same chest within one message's travel both get loot. Not verified in game.

### Allocation (`world.c`)

Lists every PC fills "first free" collide when two PCs allocate in one sync window.

- **Crop tiles** (tilling at +0x189FEB, the host's daily debris at +0x186C7A in `Map_SpawnDailyRandomEntities`, both → `Map_ForceSpawnAtFirstFreeSlot` +0x1878A0) and **furniture-registry slots** (`TileObject_AddToActiveTableAtTile` +0x191360 from `Script_VMOp_TryGiveTileObjectAndPlayDrop` at +0x21AE07 and `Marriage_FinalizeOnceAndBroadcastWedding` at +0x22913D) are host-arbitrated with `M_WALLOC`. A guest keeps a pool of entries the host reserved for it (up to 10 tiles of the field it stands on, since a charged hoe tills up to 9 at once; 2 registry slots from 4..63), renews it every 20 s (re-asks after 5 s without an answer), and takes the lowest pooled entry that is still free locally; outside a pool it fills from the last free tile (same ATTR 0x20 gate, `Map_PopulateEntitySlot` + `Tile_GetAttrAt`). The host grants from the high end, keeps the last 2 free tiles of a field and the last 4 free registry slots for itself, and skips reserved entries in its own allocations. A reservation ends when the host sees the entry filled, 10 s after the guest stops listing it, or after a 60 s lease; a leaving guest's reservations are freed (`world_player_left`).
- **Object records** (`Map_HandleSpecialTriggerEntity` +0x187A00, called at +0x140017 in `Map_SpawnAllEntities`, tail-jumped at +0x15250B in `Sprite_PlaceFromTransformStruct`, called at +0x21406E in `ScriptVMOp_SpawnMapEntityByTypeIdDispatchTable`) start from a room-hashed index in a session, so the same room picks the same records and different rooms pick different ones.

Verified with the bot: registry slots 63 and 62 granted, freed when it left.

### Day processing

| Path | What runs |
|---|---|
| `Calendar_TimeAdvance` (+0x85630, bottom-HUD tick), call +0x85815 | `Day_OnAdvance` (+0x85A60) when hour ≥ 6 on a new day; also 8:00 shipping (call +0x85710), 10/18:00 flag clears |
| `Save_SnapshotCalendarAndFriendship` (in `Player_SleepInBed`), calls +0x85D54 / +0x85D6C | `Day_OnAdvance` in a bed night |
| `Calendar_FastForwardForSleep` (+0x19BCF0, the time task's tick) | per crossed hour the 8 callbacks at work +0x48; at 6:00 the 8 at work +0xC8 (`Crop_AdvanceAllTilesForSleep`, `Weather_DayRollAndPick`, `Calendar_OnDayBoundary_RefreshMonsterFarm`); hourly `Weather_TimeAndWindTick`, `Map_RollAndRespawnDaily` |

`Day_OnAdvance` = `Sleep_RestPlayerAndVillagers`, search-spot clear, `MonsterFarm_DailyTick`, event checks, `Day_UpdateNpcDailyFlags`, `Day_RefreshNpcSchedules`, play time, flag range 752..969, `DailyRequest_PickTodayActiveNpc`, and clears main-task work +8 bit 1. There is no pass-out: staying up lets the clock pass 24:00 and 6:00.

**Rules (guest = a guest in a session):**

- Guest, all three `Day_OnAdvance` sites: only `Sleep_RestPlayerAndVillagers` and the bit-1 clear run; the day is pending until the host's full snapshot, after which `world_on_full_applied` runs `Day_RefreshNpcSchedules` (fallback: session end or 1,800 frames) and the forage rebuild of the map on display (Live refresh), and the ground items follow the host's list (Ground items).
- Guest, calendar callbacks: the two indirect calls in `Calendar_FastForwardForSleep` go through a dispatcher that skips `Crop_AdvanceAllTilesForSleep` (6:00) and `Map_RollAndRespawnDaily` (hourly table, work +0x48, registered by `FarmFieldTask_Spawn`). `Calendar_OnDayBoundary_RefreshMonsterFarm` runs: it plays each roster entry's work state machine from entry +56 to the end of the day, then sets +56 = 0 (skipping it left +56 at the previous day's end, so a guest's barn monsters stood still all day). On a guest it writes only per-PC `monster_table` bytes, and its one tool-hit call returns 0. `Day_RefreshNpcSchedules(0, NULL)` is safe: its argument reaches `Schedule_GetNpcStateForToday`, which ignores it.
- Guest, farm monsters: the single `TileObject_ApplyToolHit` call in `FarmMonster_TickFieldSweepToolUse` returns 0 (the monster still walks and animates; no tile, bin or gold changes).
- Guest, weather: both calls of `Weather_TickFieldEffects_RainWaterStormDebris` are skipped.
- Guest, shipping: skipped (§3).
- Host: everything runs; a play-site day change sends the day to everyone (§3).

### Not shared, and why

| What | Why |
|---|---|
| each player's record, skills, item pages (the item in hand is equipment slot 0), food buff, outfit, gender, watering can, Rune Medals, position | per-player; the guest's copy goes to the sidecar (§6) |
| clock seconds, calendar work +24.. (previous time, increment, flags, running byte +60, rolled mask +64) | per-PC; seconds would make the clock region change every frame |
| weather +0x3C accumulator, +0x62..+0x6F wind | advanced every tick from the gameplay RNG |
| villager +188/+192/+196 (room, x, y), +20, +48, +72..+88, +64 actor pointer | NPC positions are local; runtime state the loader resets |
| NPC AI, monster drops, map-load and scripted items, effects | local to each PC; such drops exist only on the PC that rolled them. Items a player drops, throws or knocks loose are shared (Ground items) |
| companions (`g_playerActor[1..2]`) | each PC runs its own party; the others see copies (§8). Two players can recruit the same villager at once |
| monsters | not memory regions: shared per place by the map authority's stream (§10) |
| live farm-monster positions (`Save_SerializeMonsterFarm` roster, file +0x1D9D0), monster_table location, x/y, work state, actor-here bit | local; per-PC bytes `k_monsterTableOwn` |
| appearance change `g_playerAppearanceCharId` +0xE9AC38; sound bits `g_globalGameStateFlags & 0x40000780` (the difficulty bits 0xC000 are shared: region difficulty) | per-player |
| scene context (+0xE98F68, +0xE98F98/+0xE98FA0), flag mirrors in the save | ephemeral or derived |
| `rf4_sys.sav` slot rows, occupancy, current slot, spouse arrays and names; voice and bank bits | per PC (system file); shared flags are region `sys_flags`, medals are in the payload |

### Known conflict risks

1. **Two players in one box** would duplicate or lose items under HW; solved by the container locks (§12). Moving items between two different boxes is safe.
2. **Same-window field edits:** HW keeps the host's tile; the allocation pools keep host and guests from picking the same free tile, but two players editing the same existing tile in one window still resolve host-wins.
3. **field_objects allocation:** two PCs entering different maps start from different room-hashed indexes; a collision is still possible when the hashed ranges overlap. The detach stops corruption, but that object stops being shared. Watch the log for "object record N was reused".
4. **monster_table** churn is removed: the bytes the barn roster and barn actors write on every PC are per-PC (`k_monsterTableOwn`). A remaining conflict is two PCs changing a shared byte in one window (party, a companion request, naming, affinity).
5. **Loaded barn actors:** a barn monster loaded on two PCs carries its own HP/level copy until it despawns, and the later write-back wins. A newer synced record is pushed into a loaded actor with a full stat recompute (Live refresh). A barn monster out with another player is suspended here (§8).
6. **Multi-bit REG_ fields** under BITS can merge two values into a third when written in the same window (rare: story fields are written by events that run on one PC at a time, §13).
7. **Villager fields** (+6, +17, +18, +26, +56..+58, +220..+233) are all fields the save serializer persists (loop at +0x7E620), not runtime state; +27 was runtime and is no longer synced. Per-frame churn would show in the traffic log.
8. **Classes decided:** `family_name` (+0xE3CBB7, written by `ScriptVMOp_CommitMarriageToSpouseAndFireAchievements`, read by NPC names, dialogue codes and the calendar) is the world's family name: shared HW. `tame_ring` (`g_monsterTameRecentItemsRing_3slot`, read and written by `MonsterTame_RollAttemptWithItem`) is world state used by whichever PC rolls (the map authority, §10): shared HW; two authorities rolling in one window keep the host's ring.
9. **`Calendar_SetAbsoluteDateTimeAndAdvance` sets calendar work +64 to 0xFFFF**; whether readers of +64 (`RuneMedal_PassiveTick` tests bit 2) do extra work is untested.
10. **Check, then take:** a quest script that counts items and then takes them with op 428 can lose the race between the two ops.

### Ground items (`grounditems.c`)

Players on the same place see the items each of them drops, throws or knocks loose, and only one of them can pick each up. The host keeps the table of live shared items and decides every pickup.

**How the game handles a ground item.** An item on the ground is an "item" actor made by `Item_SpawnVisualTask` (+0xE9A20): status +0x10 bit 0x10, the 28-byte record at +380, task destroy (+0x50) `j_Actor_DestroyAndFreeResources` (+0xE9E30). `ItemDrop_SpawnInWorld(record, x, y, exact)` (+0xE9840) spawns one and gives it a small throw: with `exact` = 0 it jitters the spot and the velocity from the gameplay LCG `g_mmixRandomState` (+0xE980A8), with 1 (or in a scene of type 6) it drops straight down at (x, y) and draws nothing. `Item_ApplyThrowVelocity` (+0xEA960) installs the flight tick `Projectile_TickPhysicsAndLanding` (+0xEB040); the thrower stays at +0x108 in flight. On landing the game snaps x/y to the tile grid (`& 0xFFFFF000`), clears +0x108 and calls `Actor_ReleaseHeldEntityAsProjectile` (+0xEA2F0), which installs the resting tick `Actor_TickFlyingProjectile_FallAndLand` (+0xEA5C0); an item that lands on water or a pit (tile bits 0x18) or a wall (4) is destroyed. The resting tick holds the expiry timer at +580 at 360 while fewer than 10 items are counted by the NPC streaming controller (work +62); with more it counts down (faster the more there are) and at 0 plays two sparkles (one jittered from the LCG) and `Task_MarkForDestruction` (+0xA17A0). Items of category 52 (+0x10 bit 0x1000) bounce while resting and draw the LCG on each bounce. The player's pickup press on an actor target ends in `Player_PickUpOrCarry(player, item)` (+0x1720E0) at +0x1673BB in `Player_TickFieldInteraction`, after its gates (no riding, no scene of type 2, interaction cooldown ActorInner +1859 and input lock +1880 & 0x108 clear, held id rules); `Player_AttachHeldItem` makes the item the carried entity (player +0x108, item +0x108 = player, stats +178 = id, equipment slot 0 = record). A thrown or put-down item is the same actor flying again; putting it in the bag destroys it.

**What is shared.** An item that comes to rest on this PC because of this player, once its tick is the resting tick with no carrier for 2 ticks, this PC is settled on its place (20 field-ok ticks), no scene runs and (guest) its `GI_ENTER` has gone out:

- this player's carried item (`g_playerActor[0]` +0x108 with the item bit), thrown or put down;
- what these `ItemDrop_SpawnInWorld` call sites drop (redirected through `hook_call`): crop harvest (+0x1864B1, +0x1866A8 in `Crop_BumpStatsAndRollHarvestDropAndNpcEvent`), tool hits on rocks, stumps and weeds (10 sites in `TileObject_ApplyToolHit`, also the host's farm monsters' field work), chests and breakables (+0x16652C, +0x16670C in `WorldObject_OnBreakDropLoot`), a held or equipped item that no longer fits the bag (4 sites in `Actor_ReconcileHeldAndEquipSlots`), the old held stack when a pickup does not merge (+0x1722AC in `Player_AttachHeldItem`), shearing a Wooly (+0x1E3CD6, +0x1E3F27).

Not shared (each PC keeps its own, as before): monster drops (`Actor_OnDefeatedCleanup`, the on-hit drops in `Combat_GetStatusProcMask` and `Combat_ApplyDamageAndEffects`; with `killer_loot` only the killer's PC rolls them, otherwise every PC rolls its own, §10), items a map spawns on load (`Scene_SpawnRandomItemField`, `ProcDungeon_ScatterRandomFloorItems`, the barn's daily produce and random drops), scripted drops (`Script_VMOp_Drop*`, items an NPC hands over or drops in a scene), NPC behaviour drops, and items in flight (others see a thrown item when it lands).

**Search spots.** `SearchItemMng` (tick `SearchItemMng_TickRollAndSpawnDailySpots` +0x231E80) puts up to two items on a map when the player enters it (`SearchItem_RollSpotsAndSpawnFromArchive` +0x231FF0, E8 at +0x231F33): spots and items come from `Calendar_DerivedDailyRandStream`, so every PC picks the same ones on a day (the 50 % entry roll is the gameplay RNG and differs). Work +220 map id, +224 / +232 the two item actors (flag +568 bit 4 until picked up). Only the per-map taken-today bit is saved (`search_spots_today`, synced); the items are each PC's own, so one player's pickup left the item on the other's map. A pickup of one of them (the pickup hook at +0x1673BB) is sent as `GI_SPOT` {map, x, y, `g_calendarDailyRandomSeed` +0xE94F98} to every player (the host relays a guest's); every PC removes the item at that spot from its manager's slots (+568 bit 4 cleared first, as a pickup does, so the manager's next tick clears its slot: killed with the bit set, the slot kept pointing at the freed actor; then `Task_MarkForDestruction`; the manager pointer is forgotten when sharing ends), now and whenever it spawns one there later that day (64 remembered). Two pickups of the same item in the same moment both count (no arbitration). Not verified in game.

**Ids and the table.** The sharer gives the item the id (its player index, a serial started from the tick count) and sends `GI_SPAWN` {room, place key, x, y, record}; the host adds it to its table (512 entries; full: `GI_DESPAWN` 4 to the owner, which keeps a plain item) and relays it to every synced guest whose last `GI_ENTER` names that place. A place is `g_currentRoomId` plus `monsters_place_key()` (§10). A guest sends `GI_ENTER` each time it is settled on a place (also after a fade on the same place and when its sync resumes), right after re-announcing its own items still resting there (reliable and ordered: the host has added or refused them before it lists); the host answers with every live item there and a closing `GI_ENTER` carrying the request's serial, after which the guest removes every tracked item of that place (copies and its own) and every queued spawn that was not listed since the request. **After every full snapshot** (join, resync, the host's morning, a day change, `grounditems_on_full_applied`) the guest re-announces its own items on every place and sends `GI_ENTER` with arg `GIE_ALL` (1): the host lists its whole table, and the guest removes every tracked item, on any place, that the host no longer has; a newer `GI_ENTER` sent before the answer keeps the `GIE_ALL` scope. `GI_VER` 2. An id the host removed earlier (taken, gone, owner left; a ring of the last 512) is answered with `GI_DESPAWN` 1 when it is announced again, so a guest that missed a removal while resyncing cannot bring an item back.

**Copies.** A PC on that place spawns the item with the game's own `ItemDrop_SpawnInWorld(record, x, y, 1)` as a child of `g_gameMainTask` (at most 4 per tick, not during a scene): the same spot, a short drop, no RNG draw. `g_mmixRandomState` and the `g_itemDiscoveredBitset` word of the id (+0xE94110; `Item_SpawnVisualTask` marks ids 1025..1082 discovered) are saved and restored around it. A copy's expiry timer +580 is held at 360 every tick, so copies never expire on their own: expiry follows the sharer's PC. A category-52 copy (fish) still bounces and draws this PC's LCG while it lies there, as any resting fish does. Every tracked item's task destroy +0x50 is swapped for a wrapper that forgets the actor and calls the original (only when it is still the original), so the tables never hold a freed actor.

**Pickup.** The call at +0x1673BB goes through `pickup_hook`. A target that is no shared item, or another player's press, runs the original. On the host the claim is decided at once: granted → the original runs, then the item is the host's carried item and every other copy goes (`GI_DESPAWN` 1); refused → nothing happens and a toast says "Someone else is picking that up" (another player holds a grant) or "Someone else picked that up". On a guest the press only sends `GI_CLAIM` (one at a time; the press is used up). The host grants the first claim and refuses later ones while the grant stands (a grant nobody finishes is freed after 300 ticks). With the grant the guest calls `Player_PickUpOrCarry` itself from its tick, within 30 ticks and only while the player could press again: player tick `Player_TickIdle` (+0x1701A0), `Player_TickMovementStep` (+0x171010) or `Player_TickHoldingItem` (+0x1725C0), not riding, held id as at the press, cooldown and input lock clear, no scene, the item still resting within 48 units; then `GI_TAKEN` (removed everywhere else) or `GI_RELEASE` (free again). So the winner's item goes through the game's own pickup into its own hand; a loser's press does nothing, and its copy vanishes with the `GI_DESPAWN`. The picked-up item is this player's carried item from then on: thrown again, it is shared under a new id. A shared item that becomes this player's carried item by another path is reported `GI_TAKEN` at once; one carried off by something else here (a barn monster) is reported `GI_GONE`.

**Vanishing.** A copy (or the sharer's own item) destroyed here while the field is up (expiry, water, eaten) is reported `GI_GONE` 10 ticks later if the field is still up; the host removes it everywhere, unless another player holds a grant for it (then that pickup decides). Items outlive a map change: an item actor is a child of `g_gameMainTask` and keeps its room in actor +84; `Actor_RecomputePerFrameVisibilityFlags` (+0x9FA70) sets +568 bit 0x40000000 while the player is in another room, `Scene_FinalizeMajorTransition` only moves the carried item to the new room, and nothing at the day change or in `Player_SleepInBed` removes ground items, so a dropped item is still there when the player comes back, also after a night (the 2026-10-20 two-PC test: the guest's weed stayed on its PC while the host's table had dropped it). So leaving a place reports and removes nothing: copies and the player's own items stay tracked with their place (watches go, except the carried item), and the host keeps every entry until it is taken, gone, or its owner leaves the session (no purge of empty places). A loss is counted while the field is up, on any place (an own item expiring in another room is gone for everyone, as on its owner's PC); one behind a fade or a world unload is only forgotten: the host still lists it, and the PC gets a copy back when it enters that place. A copy that is still alive is never spawned twice (a returning player's own items are its originals, not copies).

**Session changes.** A guest that disconnects: its items, on every place, are removed everywhere (its PC keeps them as plain items); its grants are freed. `M_LOADED`: only its place and grants are forgotten. On a guest whose sync drops for a moment (a resync, a lone night) sharing pauses for up to 600 ticks: tracked items cannot be picked up ("Reconnecting to the host - try again in a moment"); when the sync is back it enters again, else sharing ends. Sharing ends at once on the host when no guest is synced, and on any PC on Shift+F10 or when the host leaves (`grounditems_session_end`): copies of other players' items are destroyed, this PC's own items stay as plain items. A world unload forgets everything.

**Echo test** (`mode=local` + `RF4MP_GI_ECHO`): this PC is the host, and every item it shares gets a second copy 32 units to the right, as a guest would see it. Picking up either one removes the other; the original expiring removes the copy.

**Limits.** Items in flight are not shown to others. A copy's own effect on landing (the throw sound) plays on every PC. A script that removes an item id (`g_lastRemovedItemIdForScript`) destroys the resting items of that id on its PC, which then reports them gone everywhere. Two players' pickups of the same item are serialized by the host, so a guest's pickup waits one round trip.

## 6. Players

**Own character on slot 0.** Each player is the normal player on their own PC. A guest's character comes from the host's in-memory copy, else its sidecar record, else it is new: a new guest starts at level 1 like a new game's player (`new_character_record`, as `Game_NewGame_InitWorldData` +0x88AA0: the 100-byte record zeroed except the equip flags, HP/RP and the ATK/DEF/MAT bases from archive 14813 +32..+48, full HP/RP), with no skills, the host's equipment minus the bag, the runes, the held item, the carried item (equipment slot 0) and the spells (slots 7..10). `apply_self` first suspends the character model (§9), then writes the item records, bag slot count, the 100-byte record into `g_playerEquipmentBonus` (+0xE7294C), skills, held item, outfit, watering can and (v3, when not shared) the wallet, then runs `Actor_ReapplyEquipmentAndRecomputeStats` (+0x16CF80), restores the live HP/RP, runs `Player_PostLoadRefreshEquippedSlots` (+0x16DB40) for the HUD, and resumes the character model.

**Frey or Lest.** When the payload's `is_frey` differs from this world's player, the guest switches its own player with `Player_SetCharacterVariantLestOrFrey(actor, lest, 0)` (+0x166060, first 12 bytes checked): model, clip set, scale, shop and minimap icons, then its character-change transform and equipment rebuild, the way the game does it. Only this PC sees it; the host's save keeps its own player. Verified with `RF4MP_TEST_SWAP_GENDER` (§17).

### Payload (`GuestPayload`, version 4, 3,340 bytes)

| Offset | Field | Source |
|---|---|---|
| 0 | u16 version (4), u16 bag slot count | bag page +8 |
| 4 | stats_live[28] | actor stats (+0x130) +0..+27 |
| 32 | record[100] | stats+416..+515 (level u16 +440, xp u32 +444) |
| 132 | skills[320] | `*(actor+0x138)`: 40 × {u32 level, u32 xp} |
| 452 | food_buff[28] | actor +496: the record of the food whose buff is active. `Item_UseOnActor` (+0xB4150) copies the eaten item's record there and sets the timer; `Actor_RecomputeStats` adds its stats; `Actor_PreTickFrameCleanupAndDecay` counts the timer down and clears the item id at 0 |
| 480 | u16 outfit | actor +488 (the real outfit while a costume is on, §9) |
| 482 | u8 is_frey | actor +568 bit 0x8000000 clear |
| 483 | u8 watering_can | ActorInner +1855 |
| 484 | equip[11][28] | page 0: 0 carried, 1 weapon/tool, 2 shield, 3 accessory, 4 body, 5 helm, 6 boots, 7..10 spells |
| 792 | bag[60][28] | page 1 |
| 2472 | rune[30][28] | page 2 |
| 3312 | u32 wallet[4] | gold, lumber, stone, compost (+0xE94FA0..); applied only for a resource that is not shared |
| 3328 | u32 food_timer | actor +528 (days × 0x2A30) |
| 3332 | u32 rune_medals | +0xE704CC; applied on a guest (capped 20,000) |
| 3336 | u32 reserved | 0 |

The item in hand is equipment slot 0 (`Player_TickConsumeHeldItemAndApplyEffect` reads ActorInner +0x678 → +0x18); actor +0x108 is the carried actor (runtime, §7). v2 (3,312 B) = v3 without the wallet; v3 (3,328 B) = v4 without timer and medals. The sidecar reader accepts all three, `M_PAYLOAD` only v4. From v2/v3 the buff is cleared, because a zero timer would never expire it. A guest with no record, or a v2/v3 record, starts with 0 medals.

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

**Creation.** The creator takes the first NULL of `g_playerActor[0..2]` (+0xE15078) and, when all three are set, writes index 3 = `g_partyInner[0]` (+0xE15090, adjacent). So the code frees slot 2 when slots 1 and 2 are taken, calls it with `g_gameMainTask` (+0xE12878) as parent, and restores both arrays exactly. Monster targeting, camera, party HUD, save, sleep, companions and `Actor_DestroyAndFreeResources`' slot scan never see the body (the shared monsters add puppets as targets themselves, §10); up to 2 puppets plus 2 companions exist (the body table holds 8). The creator's `control_flags` 0x80/0x40 keep `Actor_RecomputePerFrameVisibilityFlags` from culling it.

**Inert hooks** (the scheduler calls +0x30/+0x38/+0x40 only while +0x38 is non-NULL; +0x50 on destroy):

| Hook | Player original | Puppet |
|---|---|---|
| task +0x30 pre-tick | `Player_PreTick_InputMirrorRunFlagAndPassives` (+0x165060): pad copy, RP, interact/tool volumes, facing-tile actions, trigger zones and exits | `Actor_PreTickFrameCleanupAndDecay` (+0x9FC90) only |
| task +0x38 tick | `Player_AnimEndTransition` → state machine | empty |
| task +0x40 post-tick | `Player_PostTick_StatusDamageAndFloatingWidget` (+0x165D10): motion, status damage, registration of body volumes +0xE8/+0xF0/+0xF8 | `Actor_SyncSceneNodeTransformAndAnim` (+0xA0F60) only, skipped while culled |
| task +0x50 destroy | `Player_DestroyPlayerActorTask` (+0x164FE0) | wrapper (below) |
| actor +0x48 `cb_anim_end` | `Player_AnimEndTransition` | empty |

Unregistered body volumes mean no push, no damage, no interact checks (`HitTask_Tick` only tests volumes registered this frame). ActorInner +0x758 gets 0x40108 (input locked) as a backstop. Footstep/clip sounds stay off (`actor+0x100` is armed only by `Player_StartAnimSequence`).

**Destroy wrapper.** The original zeroes `g_playerActor[inner+8]` (maybe a companion's slot by now), and `Actor_DestroyAndFreeResources` (+0x9EDC0) calls `Save_SerializePlayerEquipment` (+0xAE750), which would write the puppet's stats into the local record `g_playerEquipmentBonus`, and `Player_ClearEquippedToolSprites` (+0x1681A0), which marks the HUD's tool sprites (`g_fMenuTask` +0xE94FD8 work[185]/[186]). The wrapper snapshots both party arrays and the record, sets `g_fMenuTask` to NULL for the call, restores all of it, unseats it from a mount, unlinks a carried item and releases the body's extra clip refs.

**Spawn and despawn.** Map = `g_currentRoomId` (+0x9EC578, u16 base room id, written only by `Game_BootMainWorld` and `Scene_FinalizeMajorTransition`; ids < 64 masked `& 0xFFFC`). Field ok = `g_playerActor[0]`, `g_currentMapTask` (+0xE15188), none of `g_globalGameStateFlags` (+0xE94F6C) 0x800000 / 0x400000 / 0x1000 / 0x8000000. A body spawns after 10 field-ok frames when the peer's newest state is under 90 frames old, has `PST_IN_FIELD` and the same room. It despawns (task flag 0x100) when the field is not ok (exit fade, arrival, sleep, title), the peer is on another room, or stale. It is hidden (node flag bit 0), not despawned, while a scene runs here (`g_currentScene` +0xE98FA8), while the sender's body is hidden, and while the sender rides with no mount puppet to sit on (below).

**Transform and animation.** Written every tick, final because the puppet runs no physics: x/y +0x58/+0x5C (Q12), height +0x50, depth +0x60, render offsets +0xCC/+0xD0, facing +0x9C, tilt +0xA2, scale +0x88. The current clip is the file index at actor +0x1D0 (model = actor +0x20: +8 flags with bit 2 loop, +384 rate float, +392 time float). On a new clip: `nsFileArchive_Load` (+0x241A50) the new one, `Actor_ApplyAnimArchiveToWidget` (+0x1B6390), then `nsFileArchive_Release` (+0x241B80) the old one. Every tick: rate, and time − rate so the post-tick's advance lands on the received time; the loop bit is copied. Each body keeps an extra ref on its last 16 clips. Gender/outfit/transform/costume: the resolved model index (actor +0x1D8) and +0x220/+0x222/+0x22C/+0x1E8 are copied and the model re-attached with `Resource_AttachToTask` (+0x9F100) when it differs (`Player_SetCharacterVariantLestOrFrey` is not called on puppets: it changes shop and minimap icons). Received ids are checked against the game's file path table (§9): a model id must name a `.bfres` and a clip id a `.bfskl`, so a texture row is never attached as a model.

**Held models.** Weapon, tool, shield, second dual blade and head accessory are MCModels owned by "equip" child tasks of the actor. When the received (weapon, shield, accessory) triple differs from the one built: kill the three equip tasks, clear stats +248/+256/+264, the signal slot (actor +0x250) +224/+232/+240 and stats +180/+182/+184, then `Actor_EquipStartingItemByNpcParam(body, id, 0, NULL, 0)` (+0xD4630) for weapon, shield (or just stored when bit 15 says dual blades suppress it) and accessory. Every tick bit 0x20000 of each equip task's work +32 mirrors `equip_hide`. `Player_OnEquipChanged` is not used (it would read the local player's pages and change the local HUD).

**Carried item (held up).** Every way of taking an item in hand ends in `Player_AttachHeldItem` (+0x172170): the bag's Hold (`Inventory_OnContextMenuConfirm` +0xE57D0 spawns the visual with `Item_SpawnVisualTask` and calls `Player_OnNewToolEquippedPlayDrawAnim` +0x171FD0), picking up from the ground or a harvest (`Player_PickUpOrCarry` +0x1720E0), a fishing catch, script gives, and the respawn after a load or stats reapply (`Actor_ReapplyEquipmentAndRecomputeStats` +0x16CF80, which re-spawns the visual from equipment slot 0). It sets actor +0x108 = the item's visual actor (status +0x10 bit 0x10, record +380 = a copy of equipment slot 0) and stats +178 = its id; a carried non-item actor (status without 0x10) gets stats +178 = 1108 and is not shown. The hold ends when +0x108 goes (a throw, `Player_TickThrowItem` +0x172CC0) or both go (last unit used, `Player_DecrementItemStackAfterUse` +0x16D1D0, which also lowers the quantity of a stack in both records). Equipment slot 0 alone is not used: it is the record, not whether a visual is in hand. The visual is a sprite (the item icon, `Resource_AttachToTask` mode 2), not a model; `CarriedItem_TickSpriteFollowCarrier` (+0xEC520, node +136, run by the draw-list walk after the tick chain) hides it while the carrier's node is hidden, its control flag 0x4 is set, its +0x1CC is 24/25 or the task pool's pause level (task +0x18 → +0x70) is ≥ 4, and otherwise sets its node translation to the midpoint of the carrier's signal-slot R hand (+0x64) and L hand (+0x34) translations, 8 units up (R hand only while +0x1CC is 17/19); `Cloth_RenderSegmented` (+0xEC8E0, node +144) draws one more icon layer per unit of quantity above 1 (record word bits 11..15).

Sender: `carried` = the visual's record word (+380: id | quantity << 11) while stats +178 ≠ 0, +0x108 is an item visual and the sender is not riding. Receiver: when the id changes, kill the old item and spawn `Item_SpawnVisualTask(body task, record{word})` (+0xE9A20) as a child of the body's task, linked like `Actor_BeginCarryingHeldEntityWithCloth` (+0xEBBC0) links it (item +0x108 = carrier, node +136 = `CarriedItem_TickSpriteFollowCarrier`, node +144 = `Cloth_RenderSegmented`, node +152 = item, control flags `& ~0x124 | 0x160`); a quantity change only rewrites the item's +380 word. Its hooks are replaced: tick = copy x, y, depth, room (+0x54), facing (+0x9E) and control flag 0x4 from the body (not `Actor_TickHeldItem_FollowOrThrowOrDrop` +0xEBD90: it rolls the RNG for a slip, decrements the carrier's stack and throws); post-tick = transform sync only (no hit volume, no pickup); destroy = forget + original. `Item_SpawnVisualTask` marks ids 1025..1082 discovered in `g_itemDiscoveredBitset` (+0xE94110); that word is saved and restored around the call. Ids ≥ 0x454 have no icon and are not retried.

**Hands of an own-rig body.** The signal slot's hand translations are written only by `rf3CharNodeCallBackSignalSlot__CalculateWorld_CaptureAttachBones` (+0x9E4A0), only for a bone whose index (slot +0xD0 L hand, +0xD4 R hand) is ≥ 0, and `Resource_ResolveBoneNames` (+0xA5F00) stores −1 for a missing Bip01 name: every own-rig monster costume. So a puppet in such a costume placed the item at whatever its fresh slot held (never a hand, never on screen). This is why both items held in the 2026-10-20 test (Onion Ghost and Elefun costumes) were invisible. Every tick a body with an item and no R hand bone gets both hand translations written by `place_hands`: the topmost skeleton joint (model +352 → +32 world matrices, +80 count, translation floats 9..11, the space of node +80; −y is up) over the feet (node x/z), so the callback draws the item 8 units above the body's top; without a usable joint 24 × scale units above the feet. A body with an R hand but no L hand gets the L translation copied from the R one. Nothing else reads the translations of a bone the model lacks (CalculateWorld only pushes captured matrices into the held models). The local player in an own-rig costume has the same gap for their own item (not handled here). Not verified in game, neither this nor the human-rig path (the game's own placement).

**Mount seating.** The game seats a rider in `Player_BeginMountTransitionAndInstallTickAndAnchor` (+0xA4B70): rider +0x10 |= 0x4000, rider +0x108 = mount, node +128 = `Sprite_RecomputeBillboardBasisFromAnchorMatrix` (+0xA4FC0), node +152 = rider, node flags |= 0x2000. The draw-list walk (after the tick chain) calls node +128, which reads (node+152)->+0x108, requires rider status 0x4000, and sets the node's translation to the mount's signal slot (+0x250) floats +196..+204 and its basis to the slot's +160 matrix; it clears node +128 itself when the mount or the bit is gone. While the state has `PST_RIDING` and the companion puppet that `companions.c` named the mount (`puppet_set_mount`) has char id `mount_char`, the body is seated the same way (old node +152 kept, 0x2000 cleared again only if this code set it); the rider's streamed clip is already the riding pose. Unseat (riding ends, mount changes, mount or body destroyed: `puppet_mount_gone`) reverses all of it. A rider without a mount puppet (char skipped, stream missing, mount without a signal slot) is hidden.

**Shadows (quick menu).** `Actor_SyncSceneNodeTransformAndAnim` registers the blob shadow: `Actor_ShouldDrawShadowThisTick` (+0x17D1C0) appends the actor to the list in `g_shadowTaskWorkBuf` (+0xE95D00: u16 count, `Actor_t*[32]` at +0x20; it skips an actor whose status +0xE4 & 0x400004 is 4, a dying task and a carried item, `Actor_IsCurrentTickHeldItem` +0xE9E40 = tick is `Actor_TickHeldItem_FollowOrThrowOrDrop`). The "shadow" task (made in `Game_BootMainWorld`, spawn class 2) empties the list in its tick (`ShadowTask_Tick` +0x17D2D0) and `ShadowTask_PerSpriteCallback` (+0x17D2E0) draws one blob per non-NULL entry (it NULLs entries of dying actors itself). A task ticks only while its spawn class (flags >> 24 & 7) is not below the pool's pause level (pool +0x70, copied from +0x74 each frame by `Engine_TickFrame_WithPacing` +0x89570). The quick menu (R on the keyboard = `l1`; `f_menu_Update` +0xDB920 → `InventoryMenu_TryBeginOpen` +0xE35E0) sets `g_gameMainTask` pool +0x74 = 3 (the only immediate write of 3 to +0x74 in the exe; `Inventory_BeginActionExecutionTransition` +0xE434A writes 0); scenes and dialogue set 1/2, map transitions and `Script_RunAction` 4. At level 3 the shadow task stops but class-3 tasks still tick: the player (`Player_CreatePlayerActorTask` gives class 3) and so every puppet. The game's player is exempt because `Player_PostTick_StatusDamageAndFloatingWidget` (+0x165D10) skips its whole body, the sync included, while the pause level is ≥ 3; companions, villagers and monsters (`Actor_AllocTask`: class 2) do not tick at all. A puppet's post-tick kept syncing, so it appended itself every frame: up to 32 stacked blobs, the dark shadow seen under the other player. Now every actor this mod ticks itself syncs through `puppet_sync_node`: the game's sync, then a new last entry is dropped when the actor is already in the list (bodies, companion puppets) or always (the carried item: the game never gives a carried item a shadow, and ours does not run the held-item tick). So the body keeps moving and animating while the menu is open, with one shadow; monsters and villagers keep the game's own freeze. `puppet_shadow_forget` NULLs an actor's entries in the destroy wrappers of bodies, carried items, companion puppets and monster mirrors, because a frozen list would otherwise be drawn from a freed actor (a body can despawn while the menu is open). The list layout is byte-checked in `Actor_ShouldDrawShadowThisTick` (prologue, the rel32 load of +0xE95D00, the 32 cap, the append at +0x20); a mismatch leaves the plain sync. Not verified in game.

**Smoothing.** Per peer a 32-entry ring keyed by an unwrapped seq. A playback clock advances one sender tick per local tick, aims a delay behind the newest state (starting at 4 ticks; the delay adapts to the connection (`adaptdelay.h`): every frame the headroom (newest minus the clock, after its step) is checked; under 0.25 tick the delay grows by one tick at once, and after 120 frames whose headroom stayed above 1.25 ticks it shrinks by half a tick, down to 1.5 ticks (12 at most). A simulation of the rule settles at 1.5 ticks on a steady link, 2.5 with ±3 frames of jitter and about 4.4 with 8; it was a fixed 4 ticks before 2026-10-21, when everything looked a little behind), corrects 5% of the error per tick, snaps past 30 ticks of error and never extrapolates. Position, height, depth and facing (shortest arc) are interpolated; jumps over 64 units snap. Discrete fields come from the nearer state.

**Minimap.** Each remote player has an icon widget on this PC's minimap, built the way `MiniMap_BuildInitialIcons` (+0x139160) builds the party icons: `Sprite_SpawnFromItemId(work +72, {icon, 0, 0, 0, 0x90}, 0)` (+0x2441E0), then its blend (+964 `&~0x30000 | 0x1C0000`), alpha (+828 from +966 & 0x1F), +64/+192 = 1, and the NPC icons' z (widget +36 / sprite +812 = −55040, order 49367; `Sprite_ResyncZOrder` +0x1BD7C0), so this player's own icon (−55296) is drawn on top. Icon 4062 Lest / 4063 Frey from `PST_LEST` (what `Player_SetCharacterVariantLestOrFrey` gives the own icon); a change goes through `Sprite_RetargetToItemId` (+0x2442F0). Every tick (`puppet_tick`) it is placed with the party transform of `Minimap_UpdateNpcIcons` (+0x13C680): record = work +56 + 52·room (actor +0x54), px = rec+4 + (rec+28 · (x>>12) >> 12), py = rec+8 + (rec+32 · (y>>12) >> 12), L = `g_minimapLerpTable` (+0x4C6AC8)[work +920], `UI_SetWidgetPosition` (+0x244850)(w, (int)(2·px·L) − (12L + 634), (432(1−L) − (64L + 78)) + (int)(2·py·L)), pivot 0.5; the scale (+804/+808) is copied from the own icon (work +168), so the expanded-view transition scales it too. **Other maps:** a player on another map is shown by its newest state (room, x/y; fresh, in the field) with the rule `Minimap_UpdateNpcIcons` uses for a villager in another room: when that room's record has the same minimap image (+0) as this room's, it is placed with that room's transform; when its parent image (+40, a building on this map) is this room's image, it sits at the building's door spot (+44/+48, pivot 0.25, a few units apart per player); otherwise (another minimap, maze floors, room >= 872) it is not shown. Hidden (sprite +8 bit 0) while the body here is hidden, in maze rooms 442..453, during a scene, when work +80 has 0x400 or the own icon is hidden. Widgets are children of the minimap and are never freed here: they are forgotten when `g_minimapTask` (+0xE95C50, NULLed by its destroy `MiniMap_Render` +0x13C630) or its work changes, or the world goes down (`g_globalGameStateFlags` & 0x401000, after hiding them). The four functions are byte-checked; a mismatch or a fault turns off only the markers. Not verified in game.

**Face and effect belts.** The player body has no material (face) animation to copy: `Actor_BindMaterialAnimation` (+0x1B6770) is called by `Actor_SpawnByCharId`, `Npc_SpawnCharEventActor`, `ActionTask_LoadArchivesAndApplyEffects` and a decoration spawner, not by `Player_CreatePlayerActorTask`, so a puppet looks like the local player outside scenes (puppets are hidden in scenes). The effect belts the creator makes are left as created: they belong to the body's task and go with it (not verified beyond that).

### `PuppetState` (64 bytes, `PUPPET_STATE_VER` 4)

| Offset | Field | Source |
|---|---|---|
| 0 | u16 seq | capture counter |
| 2 | u16 map | `g_currentRoomId` |
| 4 | u8 flags | `PST_IN_FIELD` 1, `PST_HIDDEN` 2, `PST_LEST` 4, `PST_ANIM_LOOP` 8, `PST_BUSY` 0x10 (the sender runs a scene; not read by anyone), `PST_RIDING` 0x20 |
| 5 | u8 version | 4 (other versions are ignored) |
| 6 / 7 | i8 tile_x / tile_y | actor +0xCC / +0xD0 |
| 8 / 12 | i32 x / y | actor +0x58 / +0x5C |
| 16 / 20 | i32 z / depth | actor +0x50 / +0x60 |
| 24 / 26 | u16 facing / model_yaw | actor +0x9C / +0xA2 |
| 28 / 30 | u16 anim / action_state | actor +0x1D0 / +0x1CC; an own-rig costume sends the monster clip actually drawn (§9) |
| 32 | f32 anim_time | model +392 (costume: the sampled monster time) |
| 36 | i16 anim_rate_q8 | model +384 × 256 |
| 38..47 | u16 model_res, model_base, anim_base, outfit_base, outfit | actor +0x1D8, +0x220, +0x222, +0x22C, +0x1E8 |
| 48 | u16 scale | actor +0x88 |
| 50 | u16 carried | v4: `actor+0x108` +380 word (id bits 0..10, quantity bits 11..15), when stats +178 ≠ 0, the entity is an item visual (+0x10 bit 0x10) and not riding; 0 = none |
| 52 / 54 / 56 | u16 weapon / shield / accessory | stats +180 / +182 (bit 15 = suppressed) / +184 |
| 58 | u8 equip_hide | `PEQ_HIDE_PRIMARY` 1, `_SECONDARY` 2, `_TERTIARY` 4 (MCModel +8 bit 0 of the signal slot's models) |
| 59 | u16 mount_char | char id (actor +0x08) of the ridden monster (actor +0x108) while `PST_RIDING`, else 0 |
| 61 | u8 reserved[3] | zero |

## 8. Companions and mounts (`companions.c`)

Each PC shows the other players' companions (up to 2 villagers or tamed monsters) and the monster they ride, next to their player puppet ("companion puppets"). Nothing is patched; 11 functions are checked by their first 10..16 bytes.

**How the game makes them.** `g_playerActor[1..2]` are the companions (`g_companion2Actor` +0xE15088 is index 2). `Actor_SpawnAtPos(parent, char, mode, x, y)` (+0x15A4E0) is the one actor factory: char < 48 → `Npc_BuildCharNpcActorTask` (+0x15B340, a bare "char_npc": no NPC record, no schedule, no AI script); 48..253 and ≥ 359 → `Actor_SpawnByCharId` (+0x15B510, a bare "char_monster", farm slot +486 = −1; bosses 200..253 also switch the BGM and register the kill aggregate); 254..348 → `Npc_SpawnCharEventActor`; 349..358 join the party. Only `Companion_FinalizeInPartyAllocStatsAndGauge` (+0x15AB70) puts an actor into `g_playerActor[]`. A villager's actor is NPC record +0x40 (`*(+0xE9C490) + 8·id`) while it stands on the current map; one actor per villager.

**Sender.** Every 2 frames `companions_capture` packs `g_playerActor[1]`, `[2]` and, while the player rides a monster that is in neither slot, the mount (player +0x108): `M_COMPANIONS` = 8-byte header (type, from, u16 seq, u16 map, u8 count, u8 version 1) + count × `CompState`. Count 0 is sent too (the companions left).

| Off | `CompState` field (56 B) | Source |
|---|---|---|
| 0 | u8 slot | 0 / 1 = `g_playerActor[1]` / `[2]`, 2 = the mount when it is in neither |
| 1 | u8 gen | +1 when the actor in that slot changes (the receiver respawns) |
| 2 | u16 char_id | actor +0x08 |
| 4..19 | i32 x, y, z, depth | +0x58, +0x5C, +0x50, +0x60 |
| 20 / 22 | u16 facing / model_yaw | +0x9C / +0xA2 |
| 24 / 26 | u16 anim / action_state | +0x1D0 / +0x1CC |
| 28 | f32 anim_time | model +392 |
| 32 / 34 | i16 rate_q8 / u16 scale | model +384 × 256 / +0x88 |
| 36..43 | u16 model_res, model_base, anim_base, outfit | +0x1D8, +0x220, +0x222, +0x1E8 |
| 44..49 | u16 weapon, shield, accessory | stats +180/+182/+184 (villagers only) |
| 50 | u8 flags | `CSF_HIDDEN` 1 (node bit 0), `CSF_LOOP` 2, `CSF_MOUNT` 4 (the sender rides it), `CSF_VILLAGER` 8 |
| 51 | u8 equip_hide | `PEQ_*` of the three held models |
| 52 / 53 | i8 tile_x / tile_y | +0xCC / +0xD0 |
| 54 | u8 farm_slot_p1 | barn monsters: the `g_MonsterFarmTable` record (actor +486) + 1; 0 = none |
| 55 | u8 reserved | |

**Receiver.** A companion puppet is made with `Actor_SpawnAtPos(g_gameMainTask, char, 0, x, y)`, then: status &= ~(0x2 | 0x4 | 0x200 | 0x4000) and farm slot +486 = −1, so `Save_SerializePlayerEquipment` is a no-op on every destroy path (a villager puppet would otherwise overwrite the local villager's saved record), no trigger zones fire, it is not wild and never party; control |= 0xC0 (never culled or range-destroyed); task +0x30 = `Actor_PreTickFrameCleanupAndDecay`, +0x38 = empty, +0x40 = `Actor_SyncSceneNodeTransformAndAnim` only (no physics, no hit volumes: no push, damage, talk or interact), +0x50 = a wrapper (`puppet_mount_gone`, `puppet_shadow_forget`, release the extra clip refs, free the entry, original destroy), actor +0x48 = empty; the sync goes through `puppet_sync_node` (one shadow at most, §7 Shadows; a companion puppet is class 2 and does not tick in the quick menu anyway); killed with task flag 0x100. Clip, model and held-model handling are puppet.c's (villagers' held models through `Actor_EquipStartingItemByNpcParam`; monsters keep the models `Actor_SpawnByCharId` gives them). Interpolation: 16-message ring, 6 sender ticks behind, 5% drift correction, no extrapolation, jumps over 64 units snap.

**When.** A slot is shown while the field is ok here, the peer's newest message is under 90 frames old, its map is this room, the peer's player puppet exists (companions appear and vanish with it), the sampled message holds the slot, and the char is supported: 1..47 (villagers), 48..199 and 359..391 (monsters). Bosses 200..253 (BGM and kill-aggregate side effects) and 254..358 (event actors, party joins) are not shown.

**Villager rule.** A remote villager companion is not shown while that villager has an actor on this PC (record +0x40 set: on this map, or this player's own companion): one actor per villager is what every NPC system assumes. Villager copies are despawned (not hidden) while a scene runs here, so no event script finds a second actor with that char id; monster copies are only hidden. A remote companion whose barn record is in this player's own party is not shown. Echo mode skips the presence check.

**Mounts.** `companions_tick` tells puppet.c which companion puppet of a peer carries `CSF_MOUNT` (`puppet_set_mount`); the rider is seated on it (§7). The mount's clip comes from the sender's `Actor_TickHeldByCarrier` (streamed, not derived).

**Barn monsters out with another player.** A barn monster is one record of `g_MonsterFarmTable` (+0xE98FB0, 36 B: +21 home room, +22 current room, +26/+28 x/y, +32 flags: 0x1000 used, 0x800 spawn-as-companion request, 0x100 in a party, 0x80 has an actor here, 0x70 work state). While another player's stream (under 600 frames old) has record r out as a companion or mount, a barn actor of r on this PC (`g_farmMonsterMng` +0xE9ABE0, +256, 11 slots) is suspended: state tick empty, post-tick only hides the node and zeroes its velocity (no AI, no movement, no hit volumes: no talk, push or damage), destroy wrapped. It resumes unchanged when r is put away, the player leaves, its stream goes stale, or it leaves the barn list. Nothing is written to the monster table on the receiving side. When a guest leaves or goes to the title, the host returns the monsters it last had out in the shared table (`companions_return_monsters`), as `MonsterFarm_RecallCompanionAndRehome` does: flags &= ~0x970, 0x80 cleared when no actor of it exists on the host, current room = home room and a spot in the barn; records another player or the host has out are left alone. Verified with the bot (`comp R C`).

**Not handled.** Boss and event-char companions are not shown (a rider on one is hidden). A barn monster ridden on the farm, or a companion monster that also stands in this PC's barn outside the suspension rule, can appear twice. Node flag 0x2000 on the rider is copied from the game without knowing what reads it. `Npc_BuildCharNpcActorTask` picks the swimsuit model from this PC's festival flag; the streamed `model_res` overrides it on the first tick. Companion HP/KO state, emotes, voice and effects are not replicated; remote companions are invisible to monster AI (monsters never attack them).

## 9. Character models (`charmodel.c`)

"Play as any character": this PC's own player wears another character's model, chosen in the F9 panel ("Model" on the Session tab, with a search box, grouped "People" and "Monsters (own moves)") and stored in `rf4mp.ini [mp] model=<char id>` (0 = the save's own character; `RF4MP_MODEL` overrides). Cosmetic only: hit volumes, speed, reach and timing stay the player's. The others see it through the puppet's model and clip fields (§7).

**The list.** Built once a world exists from `rf3NpcParam.bin` (archive 14812, record = data + 308·id + 28, ids 1..391): a row with a model (rec +272 ≠ −1) whose file is a `.bfres` in the game's path table `g_fileArchivePathTable` (+0x57AD30, 18,179 × 256-byte UTF-16 `rom:/` paths; checked once by finding `rom:/param/rf3NpcParam.bin` at its index) and that is not Lest/Frey (models 1217/1233). Model id = rec +272 + 12584 for char 48..253, else + 933. Human rig = rec +274 = −1; own rig = a clip set at rec +274 + 12584 with at least 4 consecutive `.bfskl` files of one name stem. Duplicates of the same body are dropped. Names come from archive 16369 (`rf3TxtNpc`, entry = char id) through `Text_LoadStringFromArchive` / `Memory_Free`, cut at a fullwidth `＠` token.

**Apply.** `Player_TransformToCharacterById(actor, char)` (+0x165EB0), the retail appearance change: actor +0x0C = char, scale +0x88 = rec +28, +0x220 = model, +0x22C = model + 1, anim base +0x222 = 14497 / 14255 by rec +60, then the "char_change" task (attaches +0x220, or +0x22C − 1 + outfit when actor +488 ≠ 0, two frames later), `Actor_ReapplyEquipmentAndRecomputeStats`, `Actor_RecomputeStats`. Revert = the save's own appearance change (`g_playerAppearanceCharId` +0xE9AC38) through the same function, else the function with 0 (only while transformed: with 0 it flips Lest/Frey by the current model). Changes wait for the end of scenes and for a settled map (map task, no fade/arrival); a model the game reset (stats recompute, a scene, a load) is applied again after 60 frames, at most 5 times.

**Outfits in costume.** The outfit variant is "model + outfit − 1", which for any costume lands on another file, so while a costume is on, actor +488 = 0 and +0x22C = 933. The entry of `Actor_ApplyNpcOutfitVariant` (+0xA49B0: wardrobe, swimsuit festival, script ops 25/26, party outfit ops, `Npc_SetOutfitFlagsAndApplyVariant`) is detoured: 16 bytes are checked, `E9` goes to a thunk, and the trampoline is the displaced `mov [rsp+10h], rbx` plus a jump back to +0xA49B5. Its only `Resource_AttachToTask` call (+0xA4AE8) is redirected with `hook_call`. On the costumed player the original runs with +0x22C = the real model + 1 (saved at the first costume) and +488 = the real outfit, and its attach is suppressed, so the game's own rules decide (char caps, the swimsuit festival forcing 2). What it leaves in +488 becomes the real outfit, then +488 = 0 and +0x22C = 933 again. The real outfit is written into the record's equip-flag bits 18..23 (`g_playerEquipmentBonus` +32, stats +448) every frame, put into the payload (§6), and into actor +488 around the save (`charmodel_presave` / `charmodel_postsave`); Default shows it. The costume shows its own file of that outfit when one exists: the real variant's suffix (`NPC_PLAYER_00_SWIM.bfres` → `_SWIM.bfres`) is looked for among the 24 files after the costume's model (`NPC_N_LEON_SWIM`). Villagers with such files: Clorica, Vishnal, Forte, Kiel, Marguerite, Dylas, Arthur, Xiao Pai, Amber, Doug, Dolce, Leon (all three), Elm and the child models (pajama, swim). It is attached like the game does it (`Resource_AttachToTask`, then actor +0x48), at once on a change and again by the tick when char_change or a scene attached the plain model (also during scenes, at most 5 tries per change). Puppets get it through `model_res`. If the checks fail, outfits stay locked in costume as before. Not verified in game.

**Own-rig clips.** The player keeps the human clip set (state machine, attack timelines and weapon tables need 14497/14255), so the anim base is set back after the transform. The player's post-tick (task +0x40, `Player_PostTick_StatusDamageAndFloatingWidget` +0x165D10) is wrapped: after the original ticked the human clip (detected by the previous-time field model +388, written only by `Sprite_Tick3DAnimations_Type1` and the clip bind), the mapped clip of the monster's own set is sampled over the pose with `Sprite_Tick3DAnimations_Type1` (+0x1BAD90) on a private anim object (built by `Actor_ApplyAnimArchiveToWidget` with the model's +368 swapped, freed by `Actor_FreeAnimObject` +0x1B6710 the same way; every model field touched is restored). Mapping: human clip index 0..12 (wait, fidget, walk, run, 4 hurts, 3 knockdowns, getup, lie) map 1:1; carrying/charging walks → walk, runs → run, take/put/eat → fidget, downs and faints → their monster index, tools/weapons/spells/specials → attack 13 + h % (n − 13), the rest → wait. Looping clips run at their own pace; one-shots are stretched over the human clip's length. Held models are hidden while an own-rig costume is on (equip task work +32 bit 0x20000; mirrored through `equip_hide`). A fault in the remap turns it off for the session. `charmodel_capture_anim` puts the monster clip, its time and rate into `PuppetState`.

**Camp menu figure.** The Equipment tab's 3D figure is its own actor, not the player: `rf4CampMenuEquip_Step29_SpawnFigurineAndButton` (+0x23540) spawns it at +0x23569 through the NpcInfoApi pointer `Companion_SpawnCharByIdAndVariant_fp` (+0xE6EC38 = `Actor_SpawnByCharIdWithVariantAndScale` +0x37350) with `(task, 0, 0, 11264, 0)`: char 0 = `Actor_SpawnAtPos` → `Npc_BuildCharNpcActorTask` (a `char_npc` Lest/Frey by the player's control flag, model from its own stats), then the player's outfit +488 through `Actor_ApplyNpcOutfitVariant`; it plays ordinal 1 (`CharacterPreview_PlayRandomPoseAnim` +0x38080 with 0) and its first tick (`Npc_FinalizeTeleportAndNotify`) picks the idle clip. Every frame `BagMenu_TickSyncEquipIcons` (+0x22600) passes it (work +0xF8) at +0x2268B to `Character_TickPose3DPreview` (pointer +0xE6EC40 → wrapper +0x376A0; restarts ordinal 1 only on an ended, non-looping clip) and mirrors the held items onto it. Both sites (`FF 15` rel32) become `E8` thunk + `90`. Spawn: the game's spawn runs, then, with a costume on, the figure is dressed the way `Actor_ApplyNpcOutfitVariant` changes a body: +0x220 = the costume model, +0x22C = 933, +488 = 0, scale = the player's (the transform's rec +28) × 11264 >> 12, human rig: the player's clip set (+0x222, gender), then `Resource_AttachToTask(figure, file, 1)` with the file the player shows (the costume's variant of the real outfit) and its +0x48 callback. Own rig: the figure keeps the human set (the game's binds stay valid), and the tick thunk (keeps rcx, rdx, r8, r9, xmm0..5 and the stack, which carry the pose angle and height flag) binds the monster's wait clip (set +0) whenever another clip is bound: +0x222 = the monster set for one `Player_StartAnimSequence(figure, 1)` (+0x9F680; char 0 has no override), then back, loop bit set; its held items are hidden (equip task bit). Default: nothing changes. A fault turns it off for the session. A costume change while the menu is open shows on the next opening. Other places the player's look is drawn: the save/load slot rows (`SaveMenu_BuildSlotRow` +0x158110, Lest/Frey and outfit from each slot's save data) and the new-game name entry (`rf4NameEntryTask_Init`) keep the save's character (the costume is per PC, not in the save); the status window has no model (status icons only); the companion figures (`CompanionMenu_OnOpen_SpawnFigurineHelpAndLabels`) are companions; event actors (`EventActorMng_Tick`) are left alone. No other caller of `Actor_SpawnAtPos` builds a char-0 figure. Not verified in game.

**Checked first:** 16 bytes of the transform, the player post-tick, `Sprite_Tick3DAnimations_Type1` and `Actor_FreeAnimObject`; 10..12 bytes of the clip bind, archive load/release, text load and `Memory_Free`. A mismatch turns the choice off. The outfit detour checks 16 bytes of `Actor_ApplyNpcOutfitVariant` and that +0xA4AE8 calls `Resource_AttachToTask`; a mismatch only keeps outfits locked in costume. `RF4MP_TEST_MODEL=<char>` applies a character without storing it. Verified in game: Clorica, Chipsqueek, Bane Dragon, and back to Default from the F9 combo.

## 10. Shared monsters (`monsters.c`, `MON_VER` 4)

Players on the same place see and fight the same field and dungeon monsters. Per place one PC (the **map authority**) simulates them with the game's own encounter manager; every other PC on that place shows **mirrors** driven by its stream. Hits on mirrors go to the authority, monster attacks on a remote player go to that player's PC, and kills arrive everywhere. A **place** is a room id plus a place key: 0 outside the procedural dungeon, a maze-cell key on floors 442..453 (below). Two players are on the same map when room and place key are equal (`peer_on_my_map`: fresh `M_PLAYER` under 2 s, `PF_IN_WORLD`, synced, same room, same `M_PLACE` key).

Nothing is patched in code bytes beyond E8/E9 redirects: two target-pick sites, three tame sites, two maze-generator sites and the two tail jumps into `Boss_BeginDefeatSequence` through `hook_call`, plus pvp.c's existing pair-handler patch (a callback); events.c wraps 20 script-op slots for the boss-room intro skip (§13). One task tick pointer is swapped at runtime. 22 core functions are checked by their first 10 bytes (a mismatch disables sharing); further groups disable only their feature: adoption (7 functions), solid mirrors (1), taming (4), maze (1 + both call sites), bosses (1), test warp (2), and v4: defeat routing (the explosion tick + both jumps), grabs (2), thrown food (1), each species visual (1, the Crystal Mammoth phase 2). Without pvp.c's patch shared monsters are off (a local hit would run `Combat_ResolveHit` on a mirror).

### How the game spawns field monsters

| Piece | RVA | What it does |
|---|---|---|
| `gate_mng` task | spawned in `Game_BootMainWorld` (+0x83200..+0x8324F) | work 0x78 B (`GateMng_Init` +0x1E61D0 stores it in `g_activeKillAggregateList` +0xE9ABE8). +0/+8 gate behaviour work of gate slots 0/1, +16..+95 the map's 10 kill-list actors, +96 u8 gate cursor, +97 u8 live kill-list count, +98 u16 spawn request (room id), +100 u32 countdown, +104 the task. Tick (+0x38) = `Encounter_TickMonsterSpawnSlots` (+0x1E6240). |
| `Encounter_TickMonsterSpawnSlots` | +0x1E6240 | each frame: reaps dead gate and kill-list slots; when +98 is set (+100 = 0, `GF_FLG_QUEST_GEN_STOP` clear) loads the room's `Gen` archive, weighted-picks one gate per pattern, places it with `Encounter_SpawnMonsterFromTemplate`, scales its level, and clears +98. While +100 is non-zero on maze rooms it runs `ProcDungeon_SpawnRoomContentsByCellType` (+0x1E6EE0). |
| `Scene_FinalizeMajorTransition` | +0x140F95..+0x140FDF | on every map load: +98 = room id, +96 = 0, +100 = delay, all 12 slots = NULL. |
| `Encounter_SpawnMonsterFromTemplate` | +0x1E5990 | spawns the gate actor and its behaviour child task (tick `Companion_TickAI` +0x1E7870); returns the behaviour work (0xF0 B): +0 gate actor, +8 pattern, +12 entry, +0x38..+0x3F wave state, +0x40..+0x8F 10 spawn-slot records, +0x90 10 × the gate's monsters, +0xE0..+0xE4 quota target, engaged count, state flags, ramp, paralyzed. |
| `Companion_AcquireTarget` (misnamed: the gate's wave spawner) | +0x1E8CE0 | `Actor_SpawnFromSpawnDescriptor` (+0x1E9360: `Actor_SpawnAtPos` + the AIBN script task `MonsterScript_SpawnTaskAndLoadScript` +0x1C6120, ctx = actor +0x128) into the first free kill-list slot and the gate's own list. Map cap: count < 10. |
| other kill-list writers | `Monster_SpawnMinionAtActorPosition` +0x1E5B80 (AI op 0x42), `Monster_SpawnLeveledAndTrackInKillList` +0x138C80 (effect summons), `ProcDungeon_SpawnRoomContentsByCellType` +0x1E6EE0 (maze monsters, chests, maze bosses) | |

Spawning is RNG-driven at every step, so two PCs never produce the same monsters by themselves.

### Ids and what is shared

**id = the authority's game slot, plus a generation byte and a stream epoch.** id 0..9 = kill-list slot; 10/11 = gate slot 0/1; 12..15 = bosses (no slot). `gen` (1..255) is bumped each time a new actor takes an id; a mirror is replaced when the generation or epoch changes, and late states of a killed (id, gen) are ignored. The **epoch** names one simulation lineage: a fresh authority picks a new one, an adopter keeps the old one, so (epoch, id, gen) names one monster across authorities.

Shared: gate actors, and kill-list actors that were in a live gate's list when first seen (sticky: a monster stays shared after its gate dies), so gate waves and their AI-op minions. On maze floors and while a boss is tracked, every kill-list monster that passes the filter is shared (maze waves and mimics, boss summons). Filter: char 48..253 or 359..391, not 141..143 (chests), flags without 0x800 (boss/chest class), 0x10000 (defeat runs an event), 0x200 (companion), 0x1 (player); bosses are tracked separately (below). Never shared: story/event monsters that are not bosses, and monsters on non-maze rooms that no gate spawned (scripted spawns, sealed-room spawners).

### Roles

`monsters_tick` runs every frame after `pvp_frame`. Nothing touches an actor or the gate manager until `mp_world_ready()`. A role is per place: **OFF** (field not ok: fade, arrival, title; or a maze floor with maze sharing off), **AUTH** or **MIRROR**. On a room or place change the old links are dropped (the transition destroyed every actor) and an authority first sends a "bye" presence for the place it left.

- **Presence.** Every PC sends `MK_PRESENCE` every 15 ticks and on a flag change: `MPF_PAUSED` (its world task pool is paused: menu, scene), `MPF_AWAY` (paused ≥ 60 ticks, clears after 120 unpaused ticks), `MPF_AUTH`, `MPF_SPAWNED` (the authority's gates were placed on this visit), the player whose stream it shows, and the maze cell type. A peer's presence counts for 45 ticks.
- **Arriving (OFF).** After 20 field-ok ticks (settle): someone with `MPF_AUTH` on this place → MIRROR of it (sticky authority, no respawn); a stream already arriving → MIRROR; alone on the place → fresh AUTH; otherwise after 60 more ticks the elected player (lowest index not away) simulates and the rest mirror. A PC that becomes a mirror from OFF removes the gates and gate monsters its own spawner placed before the role was known (`kill_local_spawns`).
- **Two authorities** on one place (crossing arrivals): the higher index yields. Its monsters become mirrors in place (`demote_all`), its spawn request is kept, and it mirrors the lower index.
- **Pause handoff.** An authority that is away for at least 120 ticks after its last role change hands the place to the successor (lowest index on the place that is not away): a final reliable `MK_STATES` and `MK_GATES`, then `MK_HANDOFF{epoch, spawned}`; its own monsters become mirrors in place and it mirrors the successor.
- **Succession.** A mirror whose streamer is no longer alive (its fresh presence says another place or no `MPF_AUTH`; without presence, 45 ticks of stream silence) waits up to 90 ticks for an expected successor; if it is the successor itself it **adopts** (below). A disconnect (`monsters_forget_player`) or a handoff skips the wait.

**Spawner suppression (no exe patch).** `monsters_tick` swaps the `gate_mng` task's +0x38 from `Encounter_TickMonsterSpawnSlots` to `gate_tick` whenever it sees the original. `gate_tick` withholds the map-load request (+98, kept in `s_stashSel`, written 0) unless this PC is the settled authority, then always calls the original (its reaper keeps running). Becoming the settled authority writes the request back (gate cursor reset when both gate slots are empty; on a maze room the countdown +100 is raised to 2 so the cell's contents spawn); the game spawns this PC's gates on the next tick. A solo player's gates appear 20 ticks after arrival.

### Authority side

1. **Tracking** (`trk_update`): compares each slot with its tracked pointer (an actor is dereferenced only while it is still in its slot; a boss's lifetime comes from a destroy wrapper). When a tracked actor's tick becomes `Actor_TickPendingDestroyCountdown` (+0xA1850) or `Monster_TickExpandThenFadeAwayDeath` (+0xA97C0), its task is dying, or it leaves the slot: **KILL** if its last HP was ≤ 0, else **DESPAWN** (tamed, game-destroyed). The killer = `actor +0x120` (last attacker, written by `Combat_ResolveHit`): slot 0 / a companion → this player; a puppet → that player.
2. **States** every 2 ticks while another player is on the place (48 B per monster, at most 16), **gate records** every 30 ticks: everything an adopter needs to rebuild a gate (Gen pattern/entry, position, level, control & 0x24, hidden, HP, wave bytes, spawn records, tail bytes).
3. **Freeze exemption:** a tracked monster within ±200 × ±120 units of a puppet gets control 0x40, so `Actor_RecomputePerFrameVisibilityFlags` (+0x9FA70) does not freeze it (0x20000000) and `Actor_PreTickFrameCleanupAndDecay` does not auto-destroy it while it is far from this PC's camera; the skipped u16 timer at actor +0x38 is decremented here. The bit is removed when no puppet is near (unless the game had set it).
4. **Remote hits** (`MK_HIT`, queued, applied before the tick chain): pvp.c's victim-side method in reverse. An AttackInfo is rebuilt with owner = the attacker's puppet, the puppet is dressed (flags 8, crit, accessory bits, height 0) and restored from a snapshot afterwards, then `Combat_ResolveHit(fake, monster +0xE8)`. Defence, element, crit, status procs, stagger, knockback (away from the puppet), the damage number here and aggro are the game's. A `MK_RESULT` (damage, killed) goes back. Waits up to 90 ticks for a missing puppet or a paused pool; hits more than 400 units away are dropped.
5. **Puppets as targets:** both calls of `Monster_PickClosestVisibleTargetFromParty` (+0x1C6A70) in `Monster_TickValidateOrAcquireTarget` (+0x1CA6E7, +0x1CA7E5) go to `pick_target_hook`. It runs the original, then, for a tracked wild monster (ctx +0x28 bit 3), tests each visible puppet by the same notice law (sight `stats+220`, FOV `stats+222` around facing +0x9C, moving or within 64 sub-units, `Monster_DistanceToTarget` +0x23AA70, `Math_Atan2_Q12` +0x1B1900; scene-type rule copied) and returns the closest.
6. **Monster hits on puppets and push:** each puppet gets a private 448-byte hurt volume (shape copied once from its body volume; channel ch0, tests nothing, positioned like the body) registered every tick, with +0x98 = `Actor_CollideAndPushPairApart` (+0xA1AC0) so a tracked monster's body is pushed away from it as from a real player. The pair callback forwards only an attacker volume whose handler is `Combat_ResolveHit` and whose resolved owner is a tracked, living monster: one `MK_ATTACK` to that player, hit-stop 5/5 on the monster, spark + flash + sound on the puppet; the game records the ring entry (one hit per window). Everything else touching it is rejected.
7. **Pointer scrub:** a puppet body is freed in the frame it is killed. When a puppet disappears, every tracked monster's and mirror's +0x120, +0x118, +0x108 and AI ctx target (+0x128 → +8, only when ctx +0 is the actor) that points at it is cleared.
8. **Killer-only loot** (option, §14): for a monster a remote player killed, stats +444 (kill XP) and +288..+303 (drop ids) are zeroed before the cleanup runs.

### Mirror side

- **Spawn** on the first state of an (epoch, id, gen): `Actor_SpawnAtPos(g_gameMainTask, char, 0, x, y)` (no AI script task), `Actor_AdvanceLevelByDays` (+0xB32D0) to the sent level, the spawn puff (`Monster_PlaySpawnEntryFxAndSfx` +0x15C970) when the authority spawned it in the last 30 ticks. Mirrors of ids 0..9 and bosses go into the local kill list (companions fight them; room-clear checks, maze portals and door barriers, alerts and homing see them).
- **Inert:** task +0x38 = empty (non-NULL, or the scheduler skips pre/post too), +0x40 = render sync only, +0x50 = a wrapper that frees the entry, clears its kill-list or gate slot and releases its clip refs, then calls the original; actor +0x48 = empty; control 0x40. The actor's own post-tick, destroy, control bit and body-volume fields are saved first (adoption puts them back). Re-asserted every tick. The pre-tick stays.
- **Stream:** an 8-entry ring per mirror, played a delay behind the newest stamp (starting at 6 authority ticks; the delay adapts to the connection (`adaptdelay.h`): every frame the headroom (newest minus the clock, after its step) is checked; under 0.25 tick the delay grows by one tick at once, and after 120 frames whose headroom stayed above 1.25 ticks it shrinks by half a tick, down to `SEND_EVERY` + 0.5 = 2.5 ticks (15 at most); it was a fixed 6 before 2026-10-21; one clock per stream, 5% drift correction, snap past 60). Position, height and facing interpolated (jumps over 64 units snap); clip, flags and HP from the nearer sample; clip time interpolated within one clip. Animation as puppet.c (load, apply, release; rate pre-subtracted; loop bit; 8 extra clip refs). HP and max HP are written into the stats (HP never below 1 here). Velocity and push drift are zeroed every tick.
- **Solid body:** the body volume is registered every tick as a monster body (ch2), testing nothing, with +0x98 = `Actor_CollideAndPushPairApart`, so local bodies (player, companions, monsters) are pushed by it the way a real monster pushes; the mirror's own drift is discarded. Skipped while hidden, untouchable or outside the camera range.
- **Local hits** (pair callback): attacker handler `Combat_ResolveHit`, owner (projectile chain resolved) = slot 0 or a companion (`MHF_COMPANION`), base ≠ 0 → `MK_HIT` to the authority with this player's accessory bits; hit-stop, spark, flash, sound locally (the ring gives one hit per window, so combo chains continue). The player's interaction volume (+0x98 = `Player_HitCb_TrackNearestInteractTarget` +0x1675B0) is let through, so a mirror can become the GIVE/brush target (ActorInner +1280). A mirror never takes local damage; volumes owned by a mirror never hit anything locally.
- **Monster attacks** (`MK_ATTACK`): `Combat_ResolveHit(fake, slot 0 +0xE8)` with owner = the mirror (its own crit, knockback away from where it stands here); the mirror's actor and stats are snapshotted and restored, slot 0's +0x120 restored. Waits up to 90 ticks.
- **KILL:** HP = 0, prev x/y = position (drop spot), then `Actor_OnDefeatedCleanup` (+0xA8E00) on the mirror: XP to the local party (it loops `g_playerActor[0..2]`, not the killer), the local drop roll at the mirror, Prince Points, the farm-monster XP share, death sound and fx, destroy. Without loot (killer-only rule, not the killer): the death sound + the cleanup's fx triggers (`Action_TriggerAttacker(g_gameMainTask, 6 / 8, …)`) + destroy. **DESPAWN:** destroyed silently.
- **Removed silently** when the place changes, the role changes, the stream source changes, or an id has not been streamed for 120 authority ticks.

### Adoption and demotion

**Spawned flag through a goodbye.** Each peer keeps the place it last reported `MPF_SPAWNED` on (`spRoom`/`spPlace`); its goodbye (a presence with flags 0) does not clear it, only a new authority term of that peer on the same place without the bit does. A successor adopting a stream that ended takes "spawned" from either. Before, the goodbye wiped the bit just before the adoption, and a room whose monsters were all killed looked unspawned: the adopter released the withheld request and the whole room spawned again when the other player left.

**Adopt** (`adopt_all`, the successor of a stream, or after a handoff): (1) gates are rebuilt from their newest record with the game's own `Encounter_SpawnMonsterFromTemplate`: the room's Gen archive (zone from `g_minimapTask` work +52 and `g_encounterArchiveTable` +0x4DB1E0), the pattern's entry must match the gate's char; level, HP, control, hidden, wave, spawn and tail bytes restored, member list rebuilt from the adopted monsters (maze gates are not rebuilt); (2) bosses and (3) monsters are made real in place (`promote_restore`): the state tick and anim-end callback of a fresh monster (`Npc_FinalizeTeleportAndNotify` +0x15EB80), the actor's own post-tick, destroy, body volume and control bit, and the AI: a parked script task gets its tick back (`MonsterScript_RunnerTick` +0x1C65A0) after `MonsterScript_ResetContextState` (+0x1C62E0) with leader = its gate and the wild bit, else a new one from `MonsterScript_SpawnTaskAndLoadScript` (mode 1, wild); task flags as the descriptor spawn. Each takes its kill-list slot and is tracked with its old id and generation, keeping the epoch. A mirror whose newest state was dying gets its KILL now. Leftovers (gates without a record, other epochs) are removed. When nothing could be adopted and the authority had not spawned, the room's spawn request is released.

**Demote** (`demote_all`, an authority that yields or hands off): every tracked monster becomes a mirror in place: hooks installed, its AI script task (or a gate's behaviour task) parked with an empty tick, its kill-list slot kept; an own boss stays bound (below).

### Taming

A mirror PC's tame attempts go to the authority. The roll call `MonsterTame_RollAttemptWithItem` (+0x96F30) is redirected at +0x166E0F (`Player_TickFieldInteraction`, give in hand) and +0xA43DB (`Combat_IsImmuneToHit`, thrown food), and `MonsterFarm_HandlePetInteractionAndRollStatBump` (+0x1E3FC0) at +0x174EBD (`Player_TickBrushOrShearPet`). On a mirror they send `MK_TAME` (item id and level, the giver's level) and return −1 / handled locally (the item is spent as usual). The authority rolls on its real monster with the giver's level in place of its own: tamed (roll > 180) → the monster is destroyed silently there (mirrors get DESPAWN) and `MK_TAME_RESULT` goes back; refused (24..179) → `MonsterTame_StashRollResultAndBeginReaction` (+0x15E770) plays the eat / shake-off reaction, which streams. On the giver's PC a successful result makes the mirror real (`promote_restore`) and runs the game's success reaction on it (barn entry in the shared table, naming, companion). Petting bumps the authority's counter.

**Projectiles (effects).** A monster's ranged attack is its attack timeline's op 43 (`AnimEvent_Op43_TriggerEffectKind` +0xAC940) calling `Effect_ApplyByKindAndSpawn(task, kind, level)` (+0xECEC0) at +0xACC14; the kind handler (`g_effectKindSpawnTable` +0x4CE330) spawns the projectile as a child task of the caster along its facing +0x9E (12 units ahead, some with an RNG spread). A mirror never binds the timeline, so the other players saw the attack animation without the projectile. On the authority the call goes through `effect_hook`: for a tracked monster it sends `MK_EFFECT` (`MonEffect`: id, gen, kind, level, facing +0x9C and +0x9E, `g_mmixRandomState` +0xE980A8), queued (inside the tick chain). A mirror replays it its playback delay later (`FX_DELAY` = the adaptive delay, rounded) on its own task with the sent facings and the authority's RNG for the call (its own RNG restored after). The projectile there is visual only: `mon_pair_cb` rejects every volume whose owner chain (now up to 4 parents) leads to a mirror; the real damage arrives as `MK_ATTACK`. Kinds 46/47 (alerts broadcast to every hostile here) are not forwarded. Not covered: boss scripted actions that call the spawner directly (`g_npcScriptedActionTable` +0x4D9EC0), op 42 (`Action_TriggerAttacker`, two monster files), and homing projectiles aim at this PC's targets. Not verified in game.

**Thrown food (v4).** An item this player threw (item actor flag 0x10, thrower at +264) that touches a mirror's body plays the item sound (0x100224B), spends a charge where the game would (`InventorySlot_ShiftAndDecChargesU5` +0x46170 for a multi-use item record at +380) and sends `MK_TAME` for the record's item and level, as hand-feeding does; the pair counts as a hit, so the item ends its flight as on a real monster. Items 1102/1103/1106/1107 (the prank path) pass through. The item's own effect on the monster (heal, thrown damage) is not applied, as with hand-feeding; a boss or gate mirror only spends the item. **The reaction on the feeder's PC:** the authority's monster runs `MonsterTame_StashRollResultAndBeginReaction` (+0x15E770: emote 27, the popping heart, held for `roll` frames) and, on a failure, `MonsterTame_TickReactionAndFinalize`'s shake-off sound 0x10022CB; when `MK_TAME_RESULT` arrives, the mirror shows the same heart (`Actor_ShowEmote` +0xA52E0) and after `roll` frames (at least 24) clears it and, on a failure, plays that sound. Before, a failed tame showed nothing to the player who fed it (roll ≤ 180 is a refusal, as in the game).

### Maze floors (rooms 442..453)

The floor rooms are reused on every floor and cell, so the place key names the run, floor, layout and cell: FNV-1a of the run seed (dung work +152), the dungeon area (`g_currentBossState_modeFlag` +0xE95CF8), the floor (+168) and the door nibbles of the 14 × 10 grid, in the high 24 bits, and the cell index (+172 x + 14 · +174 y) in the low 8. An unknown layout gets a key no other PC can have.

**Identical layout.** Both calls of `Dungeon_GenerateLayoutAndSelectBoss` (+0x17B750) are wrapped: +0x17B4A5 in `Dungeon_SpawnTaskAndInitForArea` (first floor) and +0x1409D0 in `Scene_FinalizeMajorTransition` (victory portal). The first wrapper applies the run inputs agreed for (host daily seed, area, run number): seed (+144 LCG and +152), room count (+160), growth/floors (+164), level/final boss (+176). **Runs (v4).** A PC entering an area where another player is on a run (`MsgPlace.in_mode` / `in_run`, heard in the last 200 ticks) joins that run; otherwise it starts run (highest number it knows for that day and area + 1), so re-entering gives a new layout while players who enter together share one. The seed is FNV of the host's synced daily seed, the area and the run number, so every PC computes the same seed; the first PC to enter proposes the other inputs, the host keeps the first record it sees per (day, area, run) and broadcasts it (`MRUN_CANON`) in `M_PLACE`, and re-sends today's decisions in turn every 60 ticks for late joiners; a PC whose own run differs plays it until it re-enters. Both wrappers zero 2 KB of stack below the call (the generator reads path-array entries a dead-end step never wrote) and seed the global gameplay LCG `g_mmixRandomState` (+0xE980A8) from the layout LCG for the call, restoring it afterwards (the floor guardian pick draws from it).

**Cells.** Maze monsters are shared like gate monsters: the cell's contents spawn only on the authority (the withheld request keeps `ProcDungeon_SpawnRoomContentsByCellType` from running). While this PC is OFF, or a mirror without the stream yet, the countdown +100 is held at 2, so the room-clear check does not open the doors early. The authority's populated cell type (`Dungeon_MarkCurrentCellPopulated`: 1 or 4) travels in `MK_PRESENCE` and `M_PLACE`; every PC of that floor copies it into its grid, so a cell is never populated twice. The cell's treasure chests reach the other PCs through chests.c (§5 Chests and crates, maze chests).

### Bosses (char 200..253, flag 0x800, ids 12..15)

The authority tracks its bosses from the kill list (maze bosses) and the event actor list (`g_eventActorMng` +0xE98E08: +32 + 40·i actor, +1280 count), with a destroy wrapper for their lifetime. On the other PCs the boss their own event spawned is **demoted in place** into a mirror of the authority's boss (same char; its AI script task parked), so each PC's event keeps its own actor, BGM and HP bar; when no own boss appears within 120 ticks (the event was refused or the story state differs), in the maze and in echo mode a plain mirror is spawned and later rebound if the own boss appears. A boss's KILL is sent as soon as its HP reaches 0, and every PC runs the game's own defeat on its actor: `Boss_BeginDefeatSequence` (+0xA8020) → explosion → `Actor_OnDefeatedCleanup` (XP, drops, boss flags) or, with flag 0x10000, this PC's own defeat event, so each PC's story flags are set by its own event. A boss of a char the authority already killed here is sent into its defeat when it appears. While a boss is mirrored, this PC's own kill-list monsters are removed (the summons and adds exist on the authority and are streamed). Removing a bound mirror makes the own boss real again.

**Hits (v4).** An event-spawned actor (+486 ≥ 0, `Actor_SpawnByCharId`'s a3: every boss a scene spawns with `SpawnEventActor`; also chars 273..275 / 301..303) only takes hits whose attacker resolves to a player, companion or 0x10000 actor (`Combat_ResolveHit`; `Actor_SpawnAtPos` gives −1, so the Ctrl+F5 test boss is not affected). A forwarded hit on such a monster dresses the puppet as flags 8 | 0x8000 with +264 = this PC's player: `Combat_ResolveHit` resolves a 0x8000 attacker through its +264 owner, nothing else reads it, and damage, knockback, aggro and +288 stay the puppet's. A rejected forwarded hit logs the rule that rejected it (paused pool, untouchable, more than 44 units up, attack flag 0x100, status 0x20, the event-actor rule, hit frames +164). Status +172 bit 0x20 (invulnerable: intro, phase, defeat) is streamed as `MSF_UNTOUCHABLE` with control 0x20, so a mirror does not pretend to take such a hit.

**Defeats (v4).** `Boss_BeginDefeatSequence` is reached only through two tail jumps (in `Actor_OnHitDispatchKnockbackOrDefeat` and `Actor_TickKnockdownRecover`); both go to `defeat_hook`, which calls the original and returns its value. On the authority a tracked boss's KILL is sent from inside the defeat, whatever the defeat does: the explosion tick (`Monster_TickBossDefeatExplosionSequence` +0xA8790), or the story path (239 with story 390/395, 236 with 398, room 347: healed +5000, story event queued as game event 27, the boss stays; its HP may never be seen at 0), sent with `MEF_STORY`. Kill-list entries that a 240 / 248 (maze) defeat force-defeats inside the call (HP 0, `Actor_OnDefeatedCleanup`) are marked so their removal is a KILL (`MEF_CHAIN`). A mirror PC runs the game's own defeat on its actor; when that takes the story path, a bound event boss becomes this PC's real actor again (its event drives it) and a plain mirror is removed. During a 240 / 248 defeat this PC's mirrors are taken out of the kill list for the call, so they die from the authority's KILLs (with this PC's own rewards). The story defeat scene itself (map bank type 2, key ≥ 1025) stays token-gated (§13): it plays on one PC and its flags sync.

**Late joiners** of a running boss fight skip the room's intro (§13, boss rooms); the authority advertises the fight with `MPF_BOSS` in its presence.

### Grabs (v4)

A tracked monster whose tick becomes `Actor_TickGrabSlamAndThrow` (+0x161E10) with a puppet at +264 cannot hold it here (the victim's body is on its own PC, and the tick would move, damage and throw the puppet). Its grab ends on the authority the way that tick ends an invalid grab (+264 = NULL, the +72 return callback), and the victim gets one `MK_ATTACK` with `MHF_GRAB`: the slam's six pulses of rand(stats+16 + stats+28) + 1 as one base, the throw's knockdown (knockback speed 40960, launch −12288) and the status procs the throw rolls (16 · (min(level, 96) + 64)), applied by `Combat_ResolveHit` on its player. Marionetta's carry (char 231, attack flag 0x8000) is an ordinary forwarded hit: on the victim it runs `Actor_OnGrabbedByMount` with the mirror as carrier, and the carried tick (`Actor_TickWhileCarriedByMount` +0xAA1C0) follows the mirror while the mirror's action state +460 (streamed as `anim_ord`) is 17/18, throwing at 18 with anim time ≥ 36. Until the stream shows 17/18 the mirror holds +460 = 17 (at most 90 ticks). A mirror that is removed or killed clears every party actor's +272 that points at it, so the carried tick releases on its own exit path. Limits: no grab animation on the victim; grabs done by effects (bind / drain actions) still do not reach a remote player.

### Species visuals (v4, `MK_VIS`)

A mirror's post-tick is replaced (render sync only), so species post-ticks never run there. The authority sends `MK_VIS` (`MonVis`, 20 B per monster, unreliable, every 10 ticks for ids whose state changed, at least every 60 ticks) with what those post-ticks draw, and the mirror applies only that:

| Char | Post-tick | On the mirror |
|---|---|---|
| 205 / 206 (non-event) | `Boss_TickProgressiveDamageOrDeathSequenceWithSfx` +0x162750 | phase (AI ctx +184, 0..9) → model +400, the secondary animation (model +376) refreshed (`N3DAnimationObject_RefreshCurrentTimeFromVtable` +0x3C5F40, vtable 1, vtable 2 with model +216); the step sound |
| 222 | +0x8EB50 | 14 mesh-mask bits at model +0x51C (indices from the byte table +0x4BB790) |
| 246..248 | `Actor_TickMultiPartCreature_EaseFour4PartRgb…` +0x94DC0 | four RGB tints (model floats 231..236, 243..248) |
| 237 | `Actor_TickFlyingCreature_AltitudeTint…` +0x92520 | the wing-flap sound at anim time 60 in states 1 / 3 (no MK_VIS; the altitude scale is already `MonState.scale`) |
| 164 / 165 / 249 | `Actor_PostTickEnvAndSetSpriteMotionFlagFromVelocityX` +0x162B50 | model +396 = moving, from the stream (no MK_VIS) |

Not shown: the 241 spike-armour flash (effect 0x154 every 16 frames while moving; the effect may carry its own damage volume, so it is not spawned on a mirror; control 0x80000 travels as `MVF_SPIKE` for later), 225's counter (AI only), auras and effects that the boss AI starts through actions, status effects on monsters. Spawn-time auras (202/203, 225) come with `Actor_SpawnByCharId` on the mirror already.

### Drops and XP

Default ("everyone on the map"): every PC on the place runs the full cleanup for each shared kill, so every player gets the kill XP and rolls its own drops (instanced loot; items are never replicated, nothing can be duplicated between players; monster drops are not shared as ground items, §5 Ground items). Prince Points are earned per PC and `prince_points` sums them, and a request that counts kills counts on each PC. Option `killer_loot` (§14): only the killer's PC gets XP and drops; the authority still gets the PP for a remote kill.

### Echo test (`mode=local` + `RF4MP_MON_ECHO`)

This PC is the authority and also mirrors its own stream 48 units to the right; the echo puppet (peer 1) plays the other player: hits on mirrors come back as hits from the echo puppet, and real monsters attacking the echo puppet hit this player through the mirror. **Ctrl+F7** simulates "the authority left" (real monsters removed, the mirrors adopted); **Ctrl+F8** a pause handoff (real monsters demoted to parked mirrors in place, adopted back 60 ticks later). `RF4MP_MON_FORCE_MIRROR` makes a PC never simulate while another player is on its map (the bot as fake authority).

### Not handled

- Remote companions are invisible to the authority, so monsters never attack them; a mirror PC's companions' hits count (credited to their player).
- Grabs: no grab animation on the victim; effect grabs (bind / drain) do not reach a remote player (Grabs, above).
- Status effects on monsters are not shown on mirrors (stats +172 is sent, not applied); species visuals are partly shown (Species visuals, above).
- Map-object spawners (sealed rooms), scripted spawns, barn and companion monsters stay per PC.
- A thrown item's own effect (heal, thrown damage) on a mirror is not applied on the authority.

## 10b. Villagers (`npcs.c`, `NPC_VER` 1)

Every PC runs its villager schedules from the shared clock and flags; positions, wandering, walk paths, clips and who stops for a talk would differ. On each place the monster authority (§10, `monsters_place_role`) is also the villager authority. Nothing is patched: the villager actor's post-tick and destroy pointers are swapped at runtime, and the schedule task's tick while a hold runs.

**How the game runs a villager.** The NPC record (`*(*(+0xE9C490) + 8·c)`, c 1..47) is the work buffer of the villager's schedule task (`NpcSchedule_TaskCtor` +0x22B520, 0x110 B; record +176 = the task). Its tick is `NpcSchedule_Tick` (+0x22BAF0, no actor) or `NpcSchedule_TickActorBehavior` (+0x22B580); both first run `NpcSchedule_TickActorSpawnAndPlace` (+0x22BDF0), which spawns the actor at record +192/+196 when record room +188 is `g_currentRoomId`, and, with record word +20 bit 4, kills `g_currentTask` (never reached from our hooks with that bit set). Movement: `NpcSchedule_StepTowardMoveTarget` (+0x22BC10) → `Monster_TryStepWithCollision` (+0x23A900) writes velocity +0x70/+0x74; `Actor_StateTick_Idle` (+0x15FA70) turns it into a walk; the post-tick `Actor_PostTickEnvironmentalAndStatusDamage` (+0xA0530) integrates it and registers the body and interaction volumes (talk, gifts).

**Authority.** `NK_STATES` every 2 ticks (30 Hz; 3 before 2026-10-21) while another player is on the place (unreliable): u32 tick, u64 roster (bit c = villager c on the map, not in a party, not hidden for a remote party), count × `NpcState` (40 B; byte 3 = the outfit, below, 0 from builds before 2026-10-21) for the villagers that changed (all every 30 ticks). Villagers near a puppet get control 0x40, so `Actor_RecomputePerFrameVisibilityFlags` (+0x9FA70) does not freeze them.

**Mirror.** Each villager actor here is in one mode, applied by its wrapped post-tick:

| Mode | When | What |
|---|---|---|
| FOLLOW | in the roster | before the original post-tick: position, height, depth, facing (+0x9C and the target +0x9E), clip (load new, apply, release old: +0x1D0 owns one reference), loop bit, rate, time; velocity and push drift zeroed. Played a delay behind the newest stamp, interpolated (starting at 6 authority ticks, adaptive as for the puppets, `adaptdelay.h`, down to `NPC_SEND_EVERY` + 0.5 = 2.5 ticks; a fixed 6 before 2026-10-21). The local schedule keeps running (spawns and shops follow the shared clock; outfits follow the stream, below) but cannot move it. Talk, gifts, shops and requests work locally. |
| HIDE | not in the roster for 90 ticks (20 before 2026-10-21, when villagers that dropped out for a moment blinked; after 30 ticks of stream), streamed hidden, or in another player's party | node hidden, no post-tick (no volumes: no talk, no push), no motion |
| PASS | this player talks with it (scene VM +0xE3CB18 running and scene context +0x20 = it, +30 ticks), a cutscene runs here, the stream is stale, or this PC is not a mirror | the game's own |

A villager the authority has and this PC lacks is spawned the game's own way: record room = this room and +192/+196 = the streamed position, so the next schedule tick spawns it (not while the record is being removed, recruited or script-hidden here, in room 871, or during a scene; 4 tries per visit, 120 ticks apart; `RF4MP_NPC_NOSPAWN=1` turns it off). The record's own room and x/y are remembered and put back (`unforce`) as soon as this PC would drive the villager itself: the role is no longer mirror, the room changes, the authority drops it from its roster, the session ends, or a save starts (`npcs_presave`); a spawned actor is then removed by the schedule itself (control 0x40000000 with the record room elsewhere: `NpcSchedule_TickActorSpawnAndPlace` destroys it and goes back to `NpcSchedule_AI`). A record the schedule moved meanwhile stays. Left changed, the local schedule ran another map's route from a spot on this one: villagers walked through walls, stood in odd places, and were streamed that way once this PC became the authority.

**Diagnostics.** The authority logs why a villager left the roster it sends (no actor, being removed, in a party, actor +0x238 0x40000000 "on another room", another character, in another player's party; at most once a second per villager, with the record room); a mirror logs why it hid one (not in the roster for 1.5 s, hidden on the authority, in another player's party). Villagers that vanished and blinked (Doug and Vishnal on room 48, 2026-10-21) are to be traced with these.

**Held items.** A villager holds an item as the carrier of an item actor (actor +0x108, status 0x10; stats +0x130 +178 = its id), put there by `Npc_AttachHeldItem` (+0x160450) from the schedule (`NpcSchedule_TickActiveBehavior`, `Npc_RollAndAttachContextualHeldItem` with its own RNG roll, `NpcAction_Kind17_EatFood`) and scripts. The local schedule keeps running on a mirror, so each PC put items into the hands at its own times. `NpcState.held_item` carries the authority's id (0 none). A FOLLOW villager whose item differs has it removed (`Task_MarkForDestruction`, +0x108 and +178 cleared) and gets the authority's: `Item_SpawnVisualTask` (+0xE9A20; the discovered-item bits, a synced region, and the gameplay RNG saved around it) and `Actor_BeginCarryingHeldEntityWithCloth` (+0xEBBC0), the game's attach minus the carrier's tick and clip (streamed). The item's tick is then `held_follow`, not `Actor_TickHeldItem_FollowOrThrowOrDrop` (its slip and throw paths are a player's): it copies the carrier's x/y/depth, room and hide bit, as that tick begins; its node callback draws it in the hands. One change per villager every 20 ticks; the item goes when the villager leaves FOLLOW. The item is a child of the villager's own task, as the game's callers spawn theirs (`Item_SpawnVisualTask(**(record +64), …)` in `Npc_RollAndAttachContextualHeldItem` +0x2235D0, `NpcAction_Kind17_EatFood` +0x224C00, `NpcSchedule_TickActiveBehavior` +0x22D960), so it dies with the villager; its destroy (task +0x50) is wrapped so npcs.c knows while it lives, and when the villager is destroyed (also after a world teardown or Shift+F10 orphaned the hooks) a living item first gets +0x108 = NULL (`held_follow` and `CarriedItem_TickSpriteFollowCarrier` +0xEC520 read the carrier through it) and is marked for destruction. Before 2026-10-21 it was a child of `g_gameMainTask` and could outlive the villager (a use-after-free). Not verified in game.

**Outfits.** Every PC dresses its villagers itself: the schedule calls `Npc_SetOutfitFlagsAndApplyVariant` (+0x227090) at a spawn (`NpcSchedule_TickActorSpawnAndPlace`, call at +0x22C2A9) and for the night clothes at home (`NpcAction_Kind15_SleepOrExitHome`, +0x224A7E); scripts call `Actor_ApplyNpcOutfitVariant` (+0xA49B0) directly (`Script_VMOp_SetActorOutfitVariant` +0x204190, variant 3 of `ScriptVMOp_SetNpcOutfitVariantAndPersistBitsInRecord` +0x201110); effects 82/83 (`Effects_DispatchById` +0x1EA3C0) put everyone into swimsuits and back. The persistent choice is record +52 bits 5..6, which are synced (`npc_daily`, bits), so a mirror whose bits the other PC already set never makes the change itself (Kind15 tests the bits first) and its actor keeps the old clothes. `NpcState.outfit` carries the authority's actor +0x1E8 (the variant) + 1. A FOLLOW villager wearing another one (at least 10 ticks after it started following, at most one change every 60 ticks, not while it is carried: status 0x8000) gets it through `Actor_ApplyNpcOutfitVariant`, the actor-only path the script ops use (the record bits are not written): the game's own gate (actor +0x10 bit 3, per-character caps, the swimsuit-festival flag), `Resource_AttachToTask` with the outfit's model, then the actor's +0x48 callback (`Npc_FinalizeTeleportAndNotify`: idle state and clip, overwritten by the stream on the next post-tick). A held item stays in the hands (`CarriedItem_TickSpriteFollowCarrier` +0xEC520 reads the carrier's node +0x18 and +0x250 every frame). A variant the game refuses is not asked for again until the authority's changes. If the local game dresses the villager meanwhile, that becomes the local choice. When this PC drives the villager again (it is no longer a mirror, or nobody shares the world) the local choice is put back, unless the local game changed it since; a talk, a scene here or a stale stream keep the authority's clothes. charmodel.c's detour of the function's entry passes villagers through; the function is checked by its prologue bytes 5..15 (a mismatch turns only this off). Not verified in game.

**Talking.** A mirror whose player talks with a villager sends `NK_BUSY` {char, on} to the authority (reliable, re-sent every 60 ticks, off at the end). The authority holds that villager: the schedule task's tick is parked (restored on release, so the schedule continues where it stopped), `Npc_FinalizeTeleportAndNotify` (+0x15EB80) puts it into its idle state, the position is held and it turns toward the talker's puppet (`Math_Atan2_Q12` +0x1B1900). Released on `off`, 240 ticks without a refresh, the talker's puppet gone, or a role change; and put back to the game while a script scene runs on the authority's own scene VM (`g_currentSceneContext` +8 → VM, state +0x70 in 2..4; `g_currentScene` alone misses story and tutorial scenes), held again when it ends. A story scene that walks the villager (the Clorica tutorial) otherwise waited forever on a villager held for another player's talk. Its states carry `NSF_BUSY` and the talker, so every PC sees it stop and face that player.

**Parties.** A villager in a party is a companion (`g_playerActor[1..2]`): never streamed, never driven. Recruiting (`Npc_RecruitAsCompanionAndStateClean` +0x2282F0 via `Companion_AddOrSyncWithMarriageTrigger` +0x1E9FD0) writes no shared field (record +48 bit 4 is per PC), so the host arbitrates: each PC sends `NK_PARTY` (mask, seq) to the host; the host keeps one owner per villager (first claimant) and sends `NK_OWNERS` (owner[48], ack[4]) to every guest on change and every 300 ticks. Every PC hides its town copy of a villager another player owns; companions.c then shows that player's companion copy (its villager rule hides the copy only while a local actor exists that npcs.c is not hiding). A PC that recruited a villager someone else already owned, once the host has acknowledged its claim, removes it with the game's own `Companion_SyncToScene(k)` (+0x1EA160 → `Companion_DismissNpcAndRestoreSchedule` +0x228540) and a toast. A player who leaves or goes to the title loses its claims (`npcs_forget_player`); dismissing clears the claim; the town copies reappear on their local schedules. Nothing in the shared world records a party.

**Minimap.** `Minimap_UpdateNpcIcons` (+0x13C680, from `MiniMap_Tick`) draws each villager record's face icon at its actor (or record) position unless record +52 bit 0x800 (op 248 `Script_VMOp_SetNpcVisibleFlag`; synced, not touched) or record +48 bit 0x10000000 is set (the test at +0x13CBFF; the exe has no writer of that bit, and +48 is runtime state, neither saved nor synced). A villager in HIDE gets the +48 bit, so its icon goes the game's own way; it is cleared as soon as the villager is shown again or unhooked, and when nobody shares the world (re-asserted every tick). Not verified in game.

**Events and festivals.** A cutscene here puts every villager here into PASS; when it ends they snap back to the stream. When the authority runs a scene, its villagers stream what the scene does. Pause handoff applies (§10). Festival contests are not specially handled.

**Not handled.** Proximity greetings and NPC-to-NPC chats run on every PC. A hidden town copy still counts for "is X here" script checks. Non-record NPCs (travellers gated by flags, event actors 254+, festival crowds) are not synced. Not run in game yet.

## 11. Friendly fire (`pvp.c`)

Off by default; session option `friendly_fire`. With it on, this PC's attacks hit the other players' puppets here, and the victim takes the hit on its own PC through the game's own `Combat_ResolveHit` (+0xA2A50): defence, element, crit, status procs, flinch, knockback, i-frames and KO.

**Hit system.** A hit volume is 448 bytes: +0x88/+0x89 priorities, **+0x8A channel bit**, **+0x8B test mask**, +0x8C flags (1 collidable, 2 inactive, 0x408 connected, 0x40000000 done), +0x90 owner, +0x98 attacker handler, +0xA0 target handler, +0xB0/+0xB2/+0xB4 position, +0x150/+0x152 offsets, +0x130..+0x162 AttackInfo fields. Actors own body +0xE8, AttackInfo +0xF0, +0xF8. Each frame `Actor_PostTickEnvironmentalAndStatusDamage` (+0xA0530) registers volumes with `HitTask_RegisterChildTaskInChannels` (+0x243000) into the pool `g_hitTaskScratchState` (+0xE9E778: +0 pool, +0x30 u16 count); `HitTask_Tick` (+0x243260) pairs channels, and `Hit_InvokePairHandlersAndRecordRecentHitId` (+0x244010) calls `a[+0x98](a, b)` then `b[+0xA0](a, b)`. Player body = ch0 testing ch0/ch2; player weapon = ch1 testing ch2 (monster bodies); monster weapons test ch0. **Channel 7 (0x80) is never set by the game.**

**Attacker PC.** `pvp_tick` registers each visible puppet's body volume once per frame with `+0x8A = 0x80` (ch7), `+0x8B = 0`, no handlers, position as the real post-tick writes it. Only slot 0's AttackInfo tests ch7 (`g_playerActor[0]+0xF0 +0x8B |= 0x80`, cleared when off); spells copy the caster's masks, so slot 0's spells test it too. Companions, monsters, NPCs and thrown items never see a puppet's ch7 volume. The attacker handler call is patched (17 bytes at +0x2440BC) to call `pvp_pair_cb(a, b)`: when `b` is in ch7 and the attack's owner (through the projectile parent chain) is `g_playerActor[0]`, it records a `PvpHit` and returns 0, so the game records the hit (one per armed window) and sets the connected bit; it plays hit-stop 5/5, spark (action 2) + flash (3) and `SE_ATTACK_01` (0x1002279). Otherwise the shared-monster callback (`pvp_set_monster_hit_cb`, §10) is asked: 0 = not a shared-monster pair, 1 = counted (return 0), 2 = rejected (return 1, nothing recorded). Every other pair calls `a[+0x98](a, b)` as before.

**Victim PC.** `pvp_apply_incoming` queues; `pvp_tick` applies when the field is ready, no scene, the task pool is not paused, the room matches and the attacker's puppet exists (waits up to 90 frames, then `PVPR_DROPPED`; hits more than 400 units away are dropped). It builds an AttackInfo in a static 448-byte buffer (`+0x8C = 0x201`, owner = the attacker's puppet here, `+0x98 = Combat_ResolveHit`, anchor, +304..+354 from the message), dresses the puppet as the attacker (`flags +0x10 = 8`, `control_flags &= ~0x40000020`, `misc_combat_flags` 0x10000 from the message, height 0, stats+72 = sent crit, stats+408 → a stand-in accessory record with the attacker's special bits), calls `Combat_ResolveHit(fake, g_playerActor[0]+0xE8)`, restores the puppet's whole `Actor_t` (600 B), its stats block (608 B) and slot 0's +288 (last attacker), and queues a `PvpResult` (HP lost, KO bit). The attacker shows it with `DamageNumber_Spawn` over the puppet. Knockback goes away from where the attacker's puppet stands on the victim's PC.

**Damage model.** Raw attack on the attacker's PC (AttackInfo +324 from `Attack_PopulateAttackInfoFromWeaponAndStatus` +0xAB7A0 for melee, `Combat_FillAttackInfoFromEffectKind` +0xED2D0 for spells), defence on the victim's PC (`Combat_ComputeDamage` +0x95A70). Known differences: spells are replayed with a non-projectile owner (fire's melee-only ×4352/4096 boost is pre-divided out; light spells get the melee-only defence ×0.875); HP drain heals the puppet, not the attacker; no weapon or element XP on hit; heal attacks heal the victim; the attacker sees no flinch until the victim's state arrives.

**`PvpHit`** (112 B, `PVP_VER` 2): u8 victim, u8 version, u16 room, u16 flags (`PVPF_PROJECTILE` 1, `PVPF_OWNER_BOOST` 2), u16 crit_q12 (stats+72), i32 att_x/att_y, i16 anchor_x/anchor_y (volume +176/+178), u32 atk_flags (+320), i32 base_atk (+324), i32 mult_q12 (+328), i32 kb_x (+304), kb_speed (+308), launch (+312), launch_add (+316), i16 kb_strength (+332), u16 hunger (+334), u16 proc[7] (+340..+352), u16 hp_drain (+354), u32 acc_bits, u32 serial (+4), u8 reserved[4], u8 item[28] and u16 item_status (`PVPF_ITEM`), u16 pad. Flags: `PVPF_PROJECTILE` 1, `PVPF_OWNER_BOOST` 2, `PVPF_GRAB` 4, `PVPF_THROW` 8, `PVPF_ITEM` 0x10. **`PvpResult`** (12 B): u8 attacker, u8 flags (`PVPR_APPLIED` 1, `PVPR_KO` 2, `PVPR_DROPPED` 4), u16 reserved, i32 damage, u32 serial.

**Stun.** The game's stun is the hurt-stagger timer, not a status proc: AttackInfo +332 (30 + 30 × stats+60 >> 12, +20 with weapon ability bit 4, cap 900) becomes victim +576 = (+332 × victim stats+68) >> 12 in `Combat_ResolveHit` (+0xA3F20..), then `Actor_EnterHitStaggerState` (+0xA6F90, clip `dmg1_shock` above 40 frames) and `Actor_TickDamageHurtStunDecay` (+0xA70D0). `PvpHit.kb_strength` carries +332, so a PvP hit stuns the victim as it would a monster.

**Glove grab** (`pvp_grab.inc`). In the game a stunned monster is grabbed with the interact button while wearing gloves (`Player_TickFieldInteraction` +0x166770: `Npc_IsBusyOrInaccessible` +0xA6AB0 on the target, weapon category byte +4 of `*(g_itemDatabase +0x60) + 40·id` == 0x1A for stats +180, then `Player_PickUpOrCarry`); players are excluded and a puppet has no interaction volume. So:
- Every PC streams `PST_STUNNED` (0x40) when `Npc_IsBusyOrInaccessible(its player)`.
- Attacker: an interact press (rising edge of ActorInner +1832 & 5) with gloves, empty hands (stats +178 = 0) and the world running, within 40 units of a puppet whose newest state says stunned, sends a `PvpHit` with `PVPF_GRAB` (no damage) to the nearest. The next press sends `PVPF_THROW`; the hold also ends with a throw after 8 s or when the puppet goes away. A refusal (`PvpResult` without `PVPR_GRABBED`) ends it.
- Victim: a grab is taken only if its own player is stunned there, not riding and not carried already: the attacker's puppet's action state +460 is set to 17 and `Actor_OnGrabbedByMount(player, puppet)` (+0xAA020) attaches the player as Marionetta's carry does (carrier +272, hits rejected, `Actor_TickWhileCarriedByMount` +0xAA1C0 follows the carrier's +592 hand slot while its +460 is 17/18). `Combat_ResolveHit` grabs through flag 0x8000 only for char 231, so it is called directly. While held the puppet is kept at 17 every tick (its stream would overwrite it); a throw (or 10 s) sets 18 and the model's anim time (+392) to 36, and the carried tick throws the player along the attacker's facing (`Actor_BeginThrownByCarrier` +0xAA2C0). The puppet going away sets +272 = NULL and the carried tick lets go. The attacker sees it all through the victim's own stream; its own player plays no grab animation.

**Damage numbers.** The attacker spawns the number over the victim's puppet at head height (y − (u16 +0xAC << 11), as `Combat_ResolveHit` places its own), and logs what each result said (every 2 s at most), for the case where none appear.

Not verified in game.

**Thrown items.** The player's five throw calls of `Item_ApplyThrowVelocity` (+0xEA960 at +0x172E3D, +0x172FD9, +0x178947, +0x178BF8, +0x178ECC) go through `throw_hook`: an item actor (flag 0x10) this player threw (+264) also tests channel 7 on its attack and body volumes. When one meets a puppet, `item_hit` sends `PVPF_ITEM` with the item's record (+380, 28 B) and status word (+180), plays the throw-hit sound (0x100224B), spends a charge as the game does for a multi-use record (`InventorySlot_ShiftAndDecChargesU5` +0x46170) when the item can be used on a player, and counts the pair, so the item ends its flight as on a real target (one per item and window). The victim's PC does what `Combat_IsImmuneToHit`'s player branch does for a thrown item: unless its player is busy (`Npc_IsBusyOrInaccessible`), `Item_UseOnActor` (+0xB4150) with a stand-in item actor (flag 0x10, +180 status, +380 record, +264 the thrower's puppet: the only fields it reads) -- food heals and buffs, a harmful item hurts, as eating or a villager's throw -- then the player's "caught it" voice line (`Player_PlayVoiceLine_VariantRemapped` +0x16C6B0, 16777563 / 16777671). Items 1102/1103/1106/1107 (the prank path) do not reach players. **What is spent.** `Combat_IsImmuneToHit`'s player branch spends the item only when `Item_UseOnActor` used it, and that uses an item only of category ≤ 14 (`Item_ComputeEffectiveStats` +0x422C0 returns 0 above it: the rf3UseItemParam consumables) or 57 (its loot-bag branch); category = item database (*+0xE6EED0) +0x60, 40 B per id, byte +4. The thrower's PC spends it only for those; another item (a weapon, a material) stays an item and falls, as on a real target. Before 2026-10-21 every thrown item was spent (a thrown broadsword vanished). **Numbers for everyone:** `Item_UseOnActor` shows what the item did with its own `DamageNumber_Spawn` (+0xB57F0) calls (11 E8 sites: +0xB469A, +0xB46F0, +0xB4746, +0xB479C, +0xB4901, +0xB49FD, +0xB4AA3, +0xB4B48, +0xB4BDE, +0xB4C80, +0xB4D22), seen only on the victim's PC; so are a friendly-fire hit's (`Combat_ResolveHit` +0xA2E01, `Combat_ApplyDamageAndEffects` +0xA2314, `Combat_SpawnImmuneHitFeedback` +0x1DA2E7). While the victim's PC applies a thrown item or a friendly-fire hit (`apply_one`), those calls are recorded (value, kind, the two style bytes, x/y from the player, up to 8) and sent as `M_PVP_NUMBERS` (35) to every player (a guest's through the host, which relays it); each PC spawns the same numbers over the victim's puppet (logged). A number follows its actor by x/y minus the previous tick's position (actor +0x64; the number's tick +0xC5B20): the puppet keeps +0x64 up to date (set at spawn and before every streamed position), without which every number over a puppet flew off at once, so none was ever seen (2026-10-21). The item's `PvpResult` carries no damage, and a hit's none when its numbers were sent, so the attacker does not get a second number (a hit that spawned none still reports its HP loss, shown by `pvp_show_result` on the attacker's PC as before). Not verified in game.

Not handled: farm tools never hit puppets; spells with hard-coded masks (`MagicEffect_Slot83/90/166/192`) don't either; no PvP rules beyond the game's. Homing spells of slot 0 may curve toward a puppet (`Combat_FindNearestEnemyTo` +0x138720 uses the caster's mask).

## 12. Container locks (`locks.c`)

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

**Open (op 375/376).** Op return contract: 1 = run again next frame, 0 = done. If the op's state bits (+56 & 7) are non-zero, or the id is no box or station, the original runs. Otherwise the hook sends `M_LOCK` once and returns 1 (the script waits, the game keeps ticking). Granted → the original runs. Refused or no reply in 180 frames → toast "Someone else is using this." and return 0 (nothing spawned). A craft station opens with the boxes it got (`LK_ACQUIRE_ANY`) and the toast "Some storage is in use by someone else."; `collect_hook` hides the missing boxes. Toasts go to the HUD (§15); the game's own pop-up is opt-in (`RF4MP_LOCKTOAST`).

**Close.** `locks_tick` watches GSF 0x800, cleared by `Game_TickAfterFadeOutInitTwinFadeInAndInterrupt` (+0x87D16) after the return fade; boxes are released 10 frames after it drops. The release (10 frames) is longer than the delta period (6), so the last item changes travel ahead of it on the ordered channel; a grant also goes out 10 frames after it is decided, so the requester first gets the previous holder's contents. A denial goes out at once.

**Verified.** Op 375's own first call returns 1 (dispatch), then 0 once `ScriptVMHelper_WaitForFadeAndSceneChange_ReturnDoneWhen3` is done, so a few frames of 1 while the lock is asked for are the op's normal contract. The deny path returns 0 before `World_DispatchInteractionEvent`: no fade, no GSF 0x800, no main-task work +8 bit 4, no controller resume; the script goes on to its next statement and the scene ends normally. GSF 0x800 is set by `World_FireTrigger` at fire time and cleared only at +0x87D16 after the return fade (no other immediate clear of 0x800), so it covers the whole screen.

**The diary is the host's.** A guest plays the host's world and its save menu writes nothing (§3), so the save screen is refused on a guest with the toast "Only the host can write in the diary.": `OpenMenu` id 1 (`World_DispatchInteractionEvent` → `Trigger_SaveMenu`, +0x1F7727) returns 0 before the dispatch (the path a refused box takes), and the camp menu's save (`Player_OpenMenuByKind(player, 5)` +0x16CEB0, called at +0xDE268 in `FMenu_HandleBagButtonPress`) is not called.

**Op 428** (quest item take): acquires every shared box except the shop box, all or nothing, runs the original, releases. Refused: it keeps asking every 30 frames with one toast "Waiting for someone to close their storage." (it cannot be skipped: the script would pay without taking).

**Deposits** (held item thrown at a box) never wait and are never refused. A guest sends `M_DEPOSIT` and clears its hand as a success does (`Item_PackSlotFields(slot, 0, 0, 0)`, slot +24 kept). The host applies it with `Inventory_AddItemToPage` (+0x46640), or queues it (up to 128) while another player holds that box. What does not fit returns in `M_DEPOSITBACK` to the depositor's bag; anything left is logged as lost. So two deposits into the bin never overwrite each other.

**Players leaving.** `locks_player_left(peer)` (disconnect, `M_LOADED`) frees its boxes and drops its replies; its queued deposits are kept. `locks_reset()` on world unload, Shift+F10, and when a guest's host leaves. A guest without a session passes everything through. The host keeps its table even when alone, so a guest who joins while the host is in a box finds it locked.

Side effect in a session: unequipping with a full bag no longer falls back into the boxes, and crafting sees only the boxes it got.

## 13. Story events (`events.c`)

**The problem.** Every PC runs its own game and scenes start locally (entering a map, talking, walk-in boxes, the clock, flags). A scene's gate (its flags) closes on the other PCs only when its flag writes arrive, usually at the scene's end. Until then two players could both play a story scene and both run its completion part (double items, double op 536 starts, two festival contests). Rule: **a story or one-shot scene runs on one PC at a time.** Before such a scene runs its first statement, its PC must hold the scene's **event token** from the host (the arbiter, as for the locks). If another player holds it, the scene does not start this time; when it triggers again later, the flags have arrived and its own gate is closed.

### The scene-start funnel

The scene VM is the `ScriptVMContext_t` at `g_currentSceneContext` +8 (`g_currentSceneNpcAiState`, +0xE3CB18). Every scene start writes its bank slot (vm +0x20) and pc (vm +0x3C), clears the registers and frame base, sets `vm->state` (+0x70) to 4, and then either:

1. **Kick-off:** `NpcAi_StepScriptActionStateMachine(vm, 0)` (+0x23FAB0) runs the first statements at once. Its 9 E8 call sites are redirected to `kick_hook` (table below; the ninth, +0x1F6186, is inside `NpcAi_StartEventScriptAtPc` and runs only with `step_now` = 1).
2. **No step yet:** `NpcAi_StartEventScriptAtPc(ctx, bank_slot, pc, step_now = 0)` (+0x1F60C0) leaves the VM in state 4; its first statement runs in the next `NpcAi_PerFrameTick` (+0x1F0648). All 28 E8 call sites are redirected to `start_hook`, which calls the original and then gates the unstepped VM when `step_now` was 0.

The game events (`g_gameEventQueue` +0xE3CCB0, 32 × 8 B, popped while the VM is idle, dispatched through `g_npcAiEventKindDispatchTable_34` +0x4DB680) all end in one of these two paths (kind 4 talking, 14 walk-in boxes and "play scene now", 20 the town-event map scene, 24 MapEnterScene, 25 MapLeaveScene, 28 the follow-up after a fade, 31 the story-chapter map scene).

| Outcome | What events.c does |
|---|---|
| run | nothing changes |
| deny | sets `vm+0x88` (`replay_cached`): `Script_VMStep` (+0x23EF60) runs END (0xFFFF) as its first instruction, which with frame base 0 sets state 1, the native end of a scene (as a scene whose gate fails on its first line); the toast "Player N is in an event." |
| park (guest waiting for the host) | `vm->state` = 2 (waiting) and the countdown `vm+0x78` = 0x7FFFFFF0. When the reply arrives the countdown becomes 0, so the next per-frame step moves to state 4 and runs the scene; a refusal sets `replay_cached` first, so that step runs END. A parked scene with no reply runs after 180 frames (fail open). |

### Identity and classification

A scene is (bank kind, bank index, pc): the bank slot `MycfBankSlot_t` (+8 kind: 0 global, 1 primary, 2 map; +0xC bank index; +0x1C loaded), packed as `kind<<28 | bank<<16 | pc` (`EV_SCENE_ID`). pc 33060 is the engine's "no scene". Rules in order, the first match wins:

| Scene | Token key | If refused |
|---|---|---|
| primary bank 211..224 (story banks, types 69..72, chosen by `NpcAi_CheckSpecialEventCondition` +0x1FEAB0) | `EVK_STORY` 0x70000000, global | refuse |
| primary bank 48..210 (town-event and quest banks: every step, starter, map scene and reaction) | `EVK_SUBEV(bank)` 0x60000000 \| bank | refuse; a type 62 SubEventMorningScene runs on the host only |
| another primary bank, pc registered as type 50 (special thrown item: the engagement ring) | `EVK_STORY` | refuse |
| map bank, type 6 MapEnterScene or type 15 WarpArrivalScene | the scene id | **defer** (below) |
| map bank, type 3 walk-in box | the scene id | refuse; one that spawns event actors (`SC_SPAWN`) takes the boss-room skip below while another player's fight runs |
| map bank, type 17 monster defeated, 68 area cleared, or 2 with a key ≥ 1025 (boss defeat) | not gated | runs on every PC: it opens this PC's barriers and doors (none of them gives items) |
| any other primary or map scene whose reachable code has op 559 `StartFestivalContest` | `EVK_FESTIVAL` 0x71000000 | refuse |
| … op 536 `StartReservedSubEvent` / 549 `FinishCurrentSubEvent` | `EVK_SUBEV(REG_SUBEV_NOW, else REG_SUBEV_RSV)` (game-flag bits 162 / 153, 9 bits, `GameFlags_ReadField`) | refuse |
| … a reward op (423/424 `GivePlayerItem`, 457/459 reward popups, 460 `AddRewardItem`, 462 `GiveRewardItems`, 675 `ConvertMedalsToGold`) | the scene id | refuse |
| everything else: global bank, NPC talk, gifts, examine text, type 7 leave scenes, shops, beds, doors | not gated | — |

**Cost.** Ungated scenes cost one bank-range check; in NPC and map banks one or two type-list walks (`bank_has`, the walk of `Npc_FindNextActionEntryOfType` +0x23DE30) and, the first time a scene is seen, a flow-follow of its bytecode (`scan_scene`, cached per scene id, 512 slots, cleared on world reset). A gated start costs nothing on the host (its table answers at once) and one round trip of parking on a guest. A key this PC already holds is granted at once (chained scenes of one story or one town event). A grant is delayed by 10 frames when another player released the same key in the last 120 frames, so that player's deltas arrive first.

**Lifetime.** The token is held while the scene's VM runs and while `g_currentScene` is up (which covers a festival contest the scene spawned), and released 12 frames after both are over (more than the 6-frame delta period, so the release travels after the holder's flag writes). A second scene of the same key that starts in that window keeps it.

**Evidence** (the shipped PC `rf3.mc`, bundlePatch1 copy: 248 primary banks, 872 map banks, 1 global; `scan_scene` compiled into a harness from events.c and run over all 10,067 registered primary and map scenes; its op flags match the modkit's disassembler on every scene):

| Class | Scenes | Reward ops | 536 | 549 | 559 | Flag writes |
|---|---:|---:|---:|---:|---:|---:|
| not gated, global bank | 102 | 0 | 0 | 0 | 0 | 18 |
| not gated, primary (NPC talk, second banks) | 6464 | 0 | 0 | 0 | 0 | 2065 |
| not gated, map bank (examine, leave scenes, …) | 904 | 0 | 0 | 0 | 0 | 505 |
| STORY (story banks) | 359 | 9 | 0 | 0 | 0 | 216 |
| STORY (ring, type 50) | 6 | 0 | 0 | 0 | 0 | 0 |
| SUBEV (town-event banks) | 1705 | 69 | 87 | 127 | 0 | 1151 |
| SUBEV, host only (type 62 morning) | 44 | 0 | 0 | 0 | 0 | 44 |
| map scene, defer (types 6/15) | 319 | 4 | 0 | 0 | 0 | 141 |
| map scene, refuse (types 3/17/68/2≥1025) | 155 | 0 | 0 | 0 | 0 | 117 |
| FESTIVAL (op 559 by scan) | 72 | 0 | 0 | 0 | 72 | 72 |
| SUBEV (op 536/549 by scan) | 4 | 4 | 4 | 0 | 0 | 4 |
| per scene (rewards by scan) | 35 | 35 | 0 | 0 | 0 | 34 |

Without the scan the trigger-type rule would miss Volkanon's FestivalTalkDuring scenes (7 with op 559), event-actor scenes in map banks 4, 44 and 70 (65 with op 559, 4 with op 536) and 39 talk, gift and examine scenes that give items. With it, **no ungated scene contains a reward, op 536, op 549 or op 559**; ungated scenes still write flags (bit-merged and idempotent).

**Cutscenes on one PC.** A scene runs on the PC that starts it; the shared state it writes (flags, gold, items) syncs as usual. Three things a scene changes for the duration only are kept local (`mp_local_scene`: `g_currentScene`, or the scene VM `g_currentSceneContext` +8 in state 2..4; "talkToo = 0" leaves out plain villager talks, primary banks below 48 and above 224):
- **Weather** (`SetWeather` in 121 scenes: 65 map interactions, 22 town events, 19 story, ...): the five weather regions are paused while a scene runs here (`ss_set_region_paused`): the host does not send its scene weather, a guest neither applies nor restores them meanwhile but keeps the host's values as its baseline, and gets them back when the scene ends.
- **Other players' bodies:** puppets (and their minimap markers) are hidden during a cutscene here, not only while `g_currentScene` is set (script cutscenes such as the story and the tutorial do not set it).
- **Villagers:** on a mirror every villager is the local game's (`MODE_PASS`, no follow, hide or spawn from the authority's stream) while a cutscene runs here. With `g_currentScene` alone, a story map scene that teleports a villager in and walks it to the player (Forte's "Are you going somewhere?" at the castle gate: bank 212, StoryMapScene map 44 chapter 40, `TeleportActor` + `WalkActorTo` + `WaitActorMoveDone`) had Forte hidden, because the authority's world did not have her on that map, and the scene waited until the other player left the map. Not verified in game.
The clock stays shared: a scene that moves the time (`SetTime` / `SkipToTime` / `SetOrAddCalendarDate`, about 80 scenes) moves it for everyone, as the later time wins.

**Story held by another player.** `NpcAi_CheckSpecialEventCondition` (+0x1FEAB0) is the game's "a story event is available now" check. While another player holds `EVK_STORY`, a story scene started here could only be refused, and since the check stayed true (the story had not moved on yet) the game restarted it on every idle frame, each start parked for the host's answer: the player stood frozen at a crawl with "Player N is in an event" toasted every ~160 ms. Its seven event-starting call sites (+0x1EEC01 `Map_OnEnter_QueueMapEvents`, +0x1F2E72, +0x1F3080, +0x1F336F, +0x1F3506, +0x1F37A9, +0x1F740C; not the villager/monster behaviour resolvers) go through `story_check_hook`, which answers false while the story is someone else's: a BUSY note for `EVK_STORY` from the host (or, on the host, its own table) until the FREE note (at most 2 min), or 10 s after a story refusal when no note says so. Nothing starts, the player moves freely, and the check answers normally once the other player is done.

**Deferred map scenes.** A refused type 6 / 15 scene is the map's own setup (NPC placement, barriers, a first-visit scene) and must still run for this player. events.c asks again every 60 frames without parking; when the token is granted, this PC is still on that room and the VM is idle, it restarts the scene as a walk-in box does: the map bank reloaded (`MycfBankSlot_LoadBank` +0x23F9C0) if it was swapped, `g_scenePendingEventPc` (context +0x10) = pc, context +0x78 |= 1, game event 14 into the empty queue head. The kick-off at +0x1F512D then finds the token held; the scene's own gate decides, with the flags synced. Dropped on a room change or after 60 s; a grant that never started is handed back after 120 frames.

**Boss rooms (v4).** A repeatable boss room's entry scene (map bank type 6, sometimes 15) spawns the boss with `SpawnEventActor`, plays a cutscene (camera pans, walks, waits, the roar animation, shake, sound) and then sets the fight up: `PlayMusic` + `FLG_BGM_NOT_RETURN`, the room's fight flag (`SetFlagBit(99)`), `MakeActorUntameable`, `WarpMonstersToPlayer`. When such a scene (map scene of type 6 / 15, or a type 3 walk-in box that starts the fight, whose reachable code has op 153..155, scan flag `SC_SPAWN`) starts while `monsters_boss_fight_state()` > 0 (a streamed boss, a boss mirror or a peer's `MPF_BOSS` presence on this place; 2 = it was already killed here on this visit), it runs without a token and with its choreography completing at once: events.c wraps 20 slots of the action table (+0x4DB790): ops 2 and 4 (waits: one frame), 110, 125, 129, 142, 145, 149, 152, 160, 162, 164, 169, 190, 195, 197, 387, 496, 498, 502 return "done" for that VM only. Spawns, music, flag writes, `MakeActorUntameable` and `WarpMonstersToPlayer` run, so no flag is lost; this PC's own event boss is spawned and monsters.c binds it as the mirror of the authority's boss (HP bar, music, kill list, doors); the player stays where it entered. When the fight already ended, the boss goes straight into its defeat (monsters.c's killed-char rule) and the room is cleared. While the state is unknown (−1: just arrived while other players are on this map, before their presence came in, or while this PC's role on the place is not decided yet with others in the session: a boss intro run then ran in full and waited on a boss that became a mirror) the scene is parked up to 120 frames, then gated as before. Story boss intros (story banks 211..224, types 69 / 15) are refused by `EVK_STORY` as before; their flags arrive by the sync. Dialogue lines in such a scene still show; the letterbox may flash for a frame. If any of the 20 slots does not match its expected handler, the skip stays off.

**Stuck skipped intro.** A skipped intro that sits on one statement for 90 frames waits on something the skip does not cover (an op outside the 20 slots; e.g. a wait on this PC's own boss, a mirror here, whose animation never finishes): it is ended (`replay_cached`, the next step runs END; repeated every 30 frames while it still sits there, because an END inside a CALL only returns from it), and the pc is logged so the op can be added. A boss intro that started in full (state 0) and then finds the fight to be another player's (state 1: its boss was bound as a mirror) becomes a skipped intro from that frame on (`s_bossRun`). Before, a late joiner stayed frozen until the boss died or the first player left the room.

**Room already won (state 3).** An authority that saw a boss defeated on its place on this visit (`s_bossDone`: its own boss kill, or a kill it received as a mirror) and has no live boss sends `MPF_BOSSDONE` in its presence. A player who enters while it is there gets state 3, and its boss-room entry scene is refused (`V_DENY`, the toast "The boss here was already defeated."): it finds the room cleared, as the player who stayed does. Before, its intro spawned the room's next boss (Yokmir Forest: the Dead Tree after Ambrosia) on that PC alone. Nobody staying: the room starts its fight again for whoever enters, as in single player.

**No handoff to a newcomer.** A pause handoff (§10) goes only to a successor that has been on the place for 180 ticks (`HANDOFF_SETTLED`, from its first presence there). An authority paused in its own boss intro handed the room to the player arriving at that moment; that player's intro then saw itself as the authority (state 0), ran in full, and froze on its own boss once the room was handed back and that boss became a mirror. A frozen player's monster tasks do not tick during its scene, so its boss defeat sequence (and the drops it rolls) never ran either.

**Notes.** When the host has seen a token held for 60 frames it sends `M_EVENTNOTE` BUSY to every other player (toast "Player N is in an event."; the host's own player gets the same through its table) and FREE when it is released. `events_busy_text()` gives the same text to the overlay. Toasts go through `hud_toast` (a `/alternatename` falls back to `Toast_SpawnInstantMessage`); `RF4MP_EVENTTOAST=0` silences them.

**Rewards applied once.** Script items (423/424/460/462, reward popups) go to the bag of the PC that runs the scene, and every scene with such an op is gated. Gold, materials, prince points and fodder are SUM regions (the runner's delta is added once). Flags and the request word are idempotent. Town-event start/finish (536/549: em.bin INIT, `REG_SUBEV_*`, WAIT_DAY roll) hold `EVK_SUBEV(bank)`. Festival prizes and rankings: the contest start holds `EVK_FESTIVAL` until `g_currentScene` drops at the contest's teardown (one contestant per festival). Type 62 morning scenes run on the host only; type 8 DailyMorningReset runs on every PC (it only clears daily flags). Residual races double nothing: two ungated scenes raising the same host-wins field in one window lose one increment; a kill-count request (type 37, global, ungated) advanced on two PCs can lag.

**Festivals and town events that move NPCs.** At 06:00 `Day_OnAdvance_EventChecks` (+0x1F0C00) sets `REG_FESTA` / `REG_FES_STATUS` on the host; every PC gathers its NPCs at the festival from the shared flags. The contest (`SceneEvent` task +0x1DC540, spawned by op 559) builds its crowd from this PC's villagers and drives the shared `REG_FES_*` flags, so the other players' NPCs switch to their "during" and "after" lines. NPC movement inside a town-event scene happens only on the runner's PC; schedule overrides from em.bin are flags, picked up on the other PCs at their next refresh or spawn. Game event 2 (a companion leaves for a town event) runs on the host only, because only the host does the nightly pick; a guest's companion who is a participant stays in the guest's party.

**Dropped sessions.** Host: `events_player_left(peer)` (disconnect, `M_LOADED`) frees every token that player held and sends FREE notes. Guest: `events_reset` drops its tokens, any parked scene and any deferred scene.

**Open.** Which request kinds load a primary bank in 48..210 was not traced (they are gated per bank like town events). Map-bank type 2 scenes with keys below 1025 that only set a flag can play on two PCs (harmless). Scenes started by any path other than the 9 + 28 sites are not seen (none is known; every code xref to the two start functions is hooked). The bank ranges 48..210 and 211..224 come from the bank index space and the chapter table; a mod that adds banks outside them is classified by the scan only. A parked, later refused scene may flash the letterbox while parked.

## 14. Options and the in-game panel

`options.c`. Session options belong to the host: it edits them, stores them in `rf4mp.ini [options]`, and sends them as `M_OPTIONS` bits on connect and on every change; a guest never stores them and shows them greyed out. Per-PC options are each player's own. `mp.c` applies a change on the game thread when `options_version()` moves (`apply_options`).

| Id | Key | Default | Scope | Effect when applied |
|---|---|---|---|---|
| 0 | `shared_gold` | 1 | session | `ss_set_region_enabled("gold")`; off: each player's gold is their own, carried in payload v3. Turning it back on makes the host send full snapshots (the host's amount). A disabled region is left out of snapshots and deltas. |
| 1 | `shared_materials` | 1 | session | same for `materials` (lumber, stone, compost) |
| 2 | `friendly_fire` | 0 | session | `pvp_set_enabled` (§11) |
| 3 | `sleep_together` | 1 | session | on: the host's bed waits for every guest; off: the host's bed decides (§3) |
| 4 | `show_players` | 1 | this PC | off: puppets and companion puppets are removed and `M_PLAYER` / `M_COMPANIONS` are ignored |
| 5 | `show_names` | 1 | this PC | name tags (and HP bars) above the other players (§15; needs `show_players`) |
| 6 | `show_player_list` | 1 | this PC | the player list under the HP panel (§15) |
| 7 | `killer_loot` | 0 | session | `monsters_set_loot_rule`: a shared monster's drops and XP go only to the player who lands the kill (§10) |
| 10 | `show_status` | 1 | this PC | the connection status line in the lower left (§15) |

Besides the options, `[mp] model=<char id>` (`RF4MP_MODEL`) is this PC's character model (§9), set from the panel's "Model" combo (Session tab: the others see it), and `[ui] menu_size` / `hud_size` (percent, 50..250, default 100) are this PC's panel and HUD text sizes, set from the panel's "UI" tab (applied when a slider is let go).

**Panel** (`overlay.cpp`, Dear ImGui in `third_party/imgui`). RF4S renders through SDL2 with a core-profile OpenGL context. The mod replaces two RF4S.exe import-table entries of `SDL2.dll`: `SDL_GL_SwapWindow` (just before the swap it draws the panel and the HUD with the OpenGL3 backend, which saves and restores the GL state it touches; GLSL `#version 150` on GL ≥ 3.2, else 130) and `SDL_PollEvent` (while the panel is open, keyboard 0x300..0x303 and mouse 0x400..0x403 events are swallowed). The game window's WNDPROC is subclassed to feed ImGui's Win32 backend; the window is found from `wglGetCurrentDC`. While open, the tick hook also clears the pad block's edges, high bits, key bits and sticks, so the player does not move. F9 toggles it. It shows the session line (`mp_status`), on the host the join address, the forwarding result and the forwarding hint (§4), one row per player (`mp_player_row`: synced or joining, ping, in bed), in five tabs: "Session" (status, players, "Model", session options), "This PC" (the per-PC options), "Emotes" (§15), "Chat" (§15) and "UI" (sizes). Segoe UI is sized 20 px × (window height / 720, at least 1) × `menu_size`; the size is re-read every frame, so a window that grows after the overlay started (fullscreen, a resize) or a new size restyles and rebuilds the atlas before the next frame; ImGui writes no ini file. When the panel is closed, the hook starts an ImGui frame only when `hud_wants_frame()` says the HUD has something to draw; otherwise it only calls the originals.

## 15. HUD (`hud.cpp`)

HUD text is the panel font with `menu_size` taken out and `hud_size` put in (`hud_px`). All drawing goes to ImGui's background draw list from the `SDL_GL_SwapWindow` hook (no ImGui windows, so the HUD never takes input), after the frame rendered, so node translations and matrices are the ones this frame was drawn with.

- **Name tags** (`show_names`, needs `show_players`): each other player's name above its puppet in that player's colour, with a small HP bar once vitals have arrived.
- **Player list** (`show_player_list`): top-left under the HP panel at logical (6, 62) on the 240-high game image (`hud_list_x` / `hud_list_y`). Each row: a coloured dot, the name, and where that player is ("here", the map name, "elsewhere" when map names are off, "at the title", "..." when no vitals arrived for 5 s), with HP and RP bars.
- **Status line** (`show_status`, `mp_status_short`): lower left of the game image, in every game state. Guest: "In <host>'s world - ping N ms", "Joining <host>'s world ...", at the title what Story Mode does (waiting for the host to load or save, downloading, ready with the file), "The host left - playing alone", or "Could not join (<why>) - playing alone". Host: "Hosting on UDP port N - waiting for players", "<name> is joining ...", "Hosting - N other players - ping N ms" (the worst ping), or that the port could not be opened. Nothing in solo play.
- **Emotes** (`emotes.c`): the game's emote balloon (script op 211 `ShowActorEmote`) is +0xA52E0 (misnamed `Npc_StopAnimAndClearOutfitOverride`): (actor, icon) sets actor +320 = icon and, unless that icon (≥ 16) is up already, fires action 143 (`ActionConstructor_EmotionIcon` +0xC6920) at the actor, with a sound for icons 4/5, 6/8 and 14; 0 clears it. The F9 panel's "Emotes" tab (19 icons; 26, which pauses the actor, is left out) or Ctrl+1..9 (! ? heart note sweat anger blush light-bulb …, game window in front) shows one over this PC's player and sends `M_EMOTE` (31: u8 type, from, icon; reliable, the host relays it to every other synced player); every other PC shows it over that player's puppet. Each PC clears its balloons after 180 frames. Not verified in game.
- **Chat** (`chat.c`, the box in `overlay.cpp`, the log in `hud.cpp`): T opens a one-line chat box at the lower left when chat has someone to talk to (`mp_chat_active`: a session with another synced player, or `mode=local`) and input is free: in the field (no `0x401000`, `GSF_FADE`, `GSF_ARRIVING`, `GSF_FIELD_MENU`, `g_currentScene` NULL, `g_currentMapTask` set), no ActorInner +0x758 & 0x40108 (menu, talk, event) and the F9 panel closed. Enter is not used to open it: it is the keyboard's confirm key in the field. The T key-down (SDL_KEYDOWN, scancode 23, no repeat, no Ctrl/Alt/GUI) is swallowed in the `SDL_PollEvent` hook, so the game never sees it; while the box is open every keyboard event (0x300..0x303) is swallowed there and fed only to ImGui (the WNDPROC), and the tick hook clears the pad block as for the panel (`overlay_wants_input`); the mouse stays the game's. Enter sends, Escape cancels; after either the keyboard stays blocked until Enter, Escape and T have been up for 3 frames, so their key-up or a held key does not reach the game as a press. F9 while typing closes the box. A message is UTF-8, at most 120 characters (240 bytes), control characters dropped, and goes out as `M_CHAT` (36: u8 type, from, len, `len` bytes of text; reliable; the host relays it to every other synced player, like `M_EMOTE`). Every PC keeps the last 200 lines with the sender's name as it was when the line arrived (`hud_player_name`, this PC's own `hud_local_name`). The log shows the newest 8 lines (name in the player's colour, wrapped at 45% of the width) ending at 80% of the height above the box, each for 10 s with a 1 s fade, all 8 while the box is open, whenever this PC is in the field (also with a menu open); the newest line of a player younger than 6 s is also a speech bubble over that player's name tag. The F9 panel's "Chat" tab has the whole history and a line to send from. `mode=local`: the echo (Player 2) says every message back. Not verified in game.
- **Toasts** (`hud_toast` / `hud_toastf`): one line for 4 s (fading over the last 0.6 s), centred near the top, at most 4, in every game state including menus and the title. Used for joins and leaves, names ("<name> is Player N"), lock refusals, the bed wait and event notes.
- **Hidden** (tags and list, not toasts) while `g_globalGameStateFlags & 0x401000` (no world), `GSF_FADE`, `GSF_ARRIVING` or `GSF_FIELD_MENU` (0x800) is set, `g_currentScene` is up, `g_currentMapTask` or `g_currentCameraSettings` is NULL, or this PC's player has ActorInner +0x758 & 0x40108 (menu, talk, event input lock).
- **Debug** (`[mp] hud_debug=1` or `RF4MP_HUD_DEBUG`): the assumed game image (magenta), its centre (green plus), this player's node origin (red cross), every joint of its skeleton (cyan dots; they must lie on the drawn body), the head joint (orange) and the tag anchor (yellow circle). Every 5 s the log gets the positions, the rectangle and fit, the matrices, the camera state (+0xE980C0 +0x10/+0x14), and the lowest joint / topmost joint / head / tag in logical px from the node.

**World → screen.** `g_currentCameraSettings` (+0xE6E8E8) is the top-screen `GfxCTR` look-at camera; its matrices are built every frame (+0x1AD910, from `Renderer_BeginFrameSetupDualScreenDrawLists` +0x246140): cam +752 view (4 rows of 3: x, y, z axes, translation), +800 inverse view, +848 projection (16 floats, row-vector convention). The layout is the game's own: the "Player Y/Z/D" debug readout at +0x8BB20 projects the player's node translation through exactly these two matrices. `Render_GatherViewProjMatricesToUniforms` (+0x1BA1C0) fills the shaders' "View" block from the same camera (`projMtx` row j = (P[j], P[4+j], P[8+j], P[12+j]), `cameraMtx` row j = (V[j], V[3+j], V[6+j], V[9+j])). **The PC shaders mirror x:** the model shaders (`bundleMuteki` `mtk_body_v.glsl`, …) apply `Rf4PolygonOffsetSetPosZ` (`rf4lib.glsl.inc`), `_pos = vec4(-_pos.x, _pos.y, <depth>, _pos.w)`, compensating the camera's mirrored basis (`LookAtTargetViewUpdater` +0x1ADC60 builds x = z × up). So `ndc.x = -clip.x / clip.w`, `ndc.y = clip.y / clip.w`. The projection (`GfxCTR_CreateLookAtCamera` +0x2465E0, builder +0x1AE170) is a frustum: near 1, far 320000, height 0.12 at the near plane, aspect 5:3, up (0, −1, 0); no 3DS rotation, NDC +y = top; at runtime 400 × 240 at eye distance 1500.

**Which point.** Feet: the actor's scene node translation (node = actor +0x18 = the model for players, translation +80, scale +96), written by `Actor_SyncSceneNodeTransformAndAnim` (+0xA0F60, also for puppets): `(actor x + tile, actor y + height + tile, depth + 307200) / 4096` minus the map-scroll origin; up on screen is −y. Head: the model's own skeleton. Bone world matrices are at model +352 → +32 (48 bytes each, translation in floats 9..11, count u16 at +80). `rf3CharNodeCallBackSignalSlot__CalculateWorld_CaptureAttachBones` (+0x9E4A0) copies Bip01_Head into the signal slot (actor +0x250, +0x70, valid byte +0x102). Same space as the node: the mount seat writes a rider's node from these matrices. The player and villager rigs have no head-top bone, so the tag sits 0.45 × (feet − head joint) above the head joint (an estimated proportion), plus 2 logical px. A rig without Bip01_Head (own-rig monsters) uses its topmost joint + 0.15 × the height. A model without a skeleton uses `tag_height` (42 render units) above the feet. `feet_offset` is gone.

**NDC → window.** The top screen spans the whole content view, with x and y scaled independently: `Input_ReadTouchStateFromUi` (+0x3D1670) maps a touch in `MUNavigationViewContentView` to 1280×720 by the view's size, and `Input_TickPadStickPointerAndMotion` (+0x1C1780, pointer mode 1) maps that linearly to 400×240 (the bottom screen, mode 2, keeps its aspect with a 53.33 offset). In the single-screen layout `Application_RenderScene` (+0x3E9BD0) sizes the main screen to the window, and the 3D pass renders into a render target with a full-target viewport (`MCRenderDevice_OpenGL3_setRenderTarget` +0x281760). Default `hud_fit=stretch`; `fit` (the frustum's aspect, centred) is kept for comparison. The final draw of the render target into the view was not traced. The x mirror was found in the first debug run and fixed.

**Names.** `g_playerNameBuffer` (+0xE94E60, 19 bytes UTF-8) is what `Save_GetPlayerNameOrDefault` (+0x89A30) returns for dialogue substitution, NPC display names and the calendar; `rf3BackupLoadDataApply` restores it from the slot metadata on every load. Guest: its name is `[mp] name=` (read as UTF-16), `RF4MP_NAME`, or the Windows user name; `hud_apply_local_name` puts its printable-ASCII subset (no `@`, `%`, `\`, ≤ 18 bytes) into the buffer and `hud_tick` re-applies it after a load restores the host's name, so the guest's own dialogue uses its name. No region covers the buffer; side effects: script op 631 mode 0 (a name hash) rolls differently on the guest's PC, and the guest's replica metadata row shows its name after it saves. Host and local: the live buffer. The HUD and the network keep the full UTF-8 name. The ImGui atlas (overlay.cpp) holds Segoe UI's Latin, Greek and Cyrillic, plus only the characters some drawn text used (`overlay_note_text`: names, toasts, map names, panel rows, character names). Those are merged in from Meiryo/MS Gothic (kana, kanji), Microsoft YaHei/JhengHei (other hanzi), Malgun Gothic (Hangul), Leelawadee UI (Thai), Nirmala UI (Indic), Segoe UI and Segoe UI Symbol (the rest), earlier fonts winning. A new character rebuilds the atlas between frames; font files and the CPU texture copy are freed after each build.

**Map names.** Loaded the way `Minimap_BuildLocationNameLabel` (+0x138DB0) does: `Text_LoadStringFromArchive(&buf, 15185, room + 1)` (+0x232290), copied, `Memory_Free(0, buf.ptr)` (+0x1B1410). In `hud_tick` only, in the field, at most one lookup per tick, each room once per session; both functions' first 12 bytes are checked first, and a fault turns map names off. Text from a fullwidth `＠` onward is cut; an empty name or one starting with `_` becomes "map N".

**Vitals.** `hud_capture_vitals` reads `g_playerActor[0]` stats: HP +0, RP +4 (Q12), HP max +8, RP max +12, plus `g_currentRoomId` and in-field; sent as `M_VITALS` every 30 frames.

## 16. Quality-of-life fixes (`fixes.c`, every mode, also `mode=off`)

| Fix | ini `[fixes]` | Site | What |
|---|---|---|---|
| Frame limiter | `frame_limiter=1`, `frame_limiter_threshold_ms=2` | `call [__imp__Thrd_yield]` at +0x1A7C0 inside the 16 ms spin loop of `MageApplication_RenderScreen` (+0x1A794, 94 bytes checked) | a cave: `SDL_Delay(1)` (thunk +0x3F9FD6) while more than the threshold remains (`g_lastFrameTime` +0xDEF550 + 0.016 − now), else `_Thrd_yield` (+0x443150). Same 60 fps; measured 77% → about 30% of a core. |
| Return to Title crash | `return_to_title_fix=1` | `call SaveLoadMenu_RefreshTitleLabelFont` at +0x157D84 in `rf3MenuSaveLoad_TickReturnToTitleFade` | NOP 5 bytes (docs/43 §10 "Fix A") |

## 17. Testing

**Always use a copy of the saves.** `storage=<folder>` / `RF4MP_STORAGE` points the game at a base folder holding `Rune Factory 4 Special\`. Two RF4S instances on this VM crash VMware's SVGA 3D driver (`vm3dmp.sys`), so two-game tests need a second PC; the bot guest covers the host side meanwhile.

**Unit tests** (host-only, no game):

- `tests/net_test.c` (`build_net_test.bat`): handshake + accept blob, rejection and hostname lookup, unreliable, 10,000 ordered messages each way, a 4 MB message, 20% loss + reordering with a 2 MB message inside 3,000, throughput at 100 ms RTT clean and with 1% loss, a frozen game thread keeps the link while a silent peer times out, three guests with a fourth turned away, broadcast, leave + rejoin, shutdown.
- `tests/state_sync_test.c` (`build_state_sync_test.bat`, `/W4 /WX`): one host and two guests with fake images and pointer-reached blocks; every rule and addressing mode, crossing messages, rebinds, host-only restore; checks the real catalogue (62 regions, 137,130 bytes; full snapshot bound 140,448). The per-byte ignore pattern (`ign_pat`) is covered by a scratch test so far, still to be folded into `state_sync_test.c`.
- `tests/sidecar_test.c` (`build_tests.bat`): the sidecar container.
- `tests/sharedfiles_test.c` (`build_tests.bat`): the shared-files exchange (host list, guest cache compare and prune, requests, packed and raw files, a damaged file, an empty list) in one process with a loopback `mp_send`; the index hook is not exercised.
- `tests/upnp_probe.c` (`build_upnp_probe.bat`): `--selftest` (parsers and a fake IGD, 44 checks), or the real router (§4).

**`mode=local`** (§3): puppet echo 30 frames late, 32 units right; PvP hits on the echo; companion copies beside the echo; the echo named "Echo" in the HUD; shared monsters with `RF4MP_MON_ECHO`.

**Bot host** (`tests/bot_host.c`, `build_bot_host.bat`): `bot_host.exe <RF4S.exe> <save folder> [slot file] [port] [seconds]` plays the host for a real game started as the guest (one game instance). On connect it sends `M_OPTIONS` (`BOT_OPTIONS`, default 0x20D), `M_SAVES` of the folder (e.g. `rf4mp\test_host\Rune Factory 4 Special`) and `M_HOSTSTATE` {in the world, the slot file, its stamp}; it answers `M_SAVESREQ` and logs `M_LOADED`, player flags and uploads; no snapshots. Commands (`BOT_CMD`): `state W S`, `touch` (newer last-write time on the slot file, as a host save), `text T`, `quit`. Verified 2026-10-20: Story Mode on the guest's title loaded slot 3 straight away (`quick join: loading` → `save applied` → `arrived in the world` within 1 s, `M_LOADED` 3 at the bot); with the host at the title the toast showed and the submenu opened, and after `state 1 3` the next press joined; after `touch` the guest asked for the folder, rewrote it, re-read `rf4_sys.sav` and the press joined.

**Bot guest** (`tests/bot_guest.c`, `build_bot.bat`): `bot_guest.exe <RF4S.exe> <slot file> [host] [port] [seconds]`. It joins with RF4S.exe's identity, receives the save folder, reports the slot as loaded, applies the full snapshot to a fake memory image, echoes the host's player state back 48 units to the left (the host sees a puppet), adds 500 G through a `gold` delta after 15 s, reports `PF_IN_BED` at `BOT_BED_AT` seconds (default 25, 0 = never) and runs its own night when it sees the host's `PF_NIGHT` while in bed, and logs every received delta by region. It polls a command file (`BOT_CMD`, default `bot_cmd.txt`; read, then deleted), one command per line: `bed 1|0`, `gold N`, `dump F`, `tile F S w0 w1 w2`, `till F X Y`, `clear F S`, `ask P N` (an allocation pool, §5), `give P`, `pools`, `ptill F X Y` (till from the pool like a real guest), `comp R C` / `comp off` (stream a companion of char C that is barn record R, 96 units left of the host), `saved` (send `M_SAVED`, as a guest's save menu does), `quit`.

**Test knobs** (environment; read once unless noted):

| Knob | Effect |
|---|---|
| `RF4MP_MON_ECHO` | `mode=local`: this PC simulates and mirrors its own monsters 48 units right (§10) |
| Ctrl+F7 / Ctrl+F8 | echo mode: the authority leaves (mirrors adopt) / a pause handoff in place and back after 60 ticks |
| `RF4MP_TEST_WARP=room,x,y[,area]` + Ctrl+F6 | warp the player with the game's hole-fall warp (`Actor_BeginHoleFallWarp` +0xAAB40); with an area ≥ 0, `Dungeon_BeginArea` (+0x17AED0) first, so room 442 starts a fresh run of that dungeon area |
| `RF4MP_TEST_BOSS=<char 200..253>` + Ctrl+F5 | spawn that boss 64 units right of the player into a free kill-list slot with its AI script (as ProcDungeon spawns maze bosses), to test boss sharing without its event |
| `RF4MP_TEST_BOSS_HP=<n>` | the Ctrl+F5 test boss spawns with HP n (capped at its max) and its invulnerability bits (status 0x20, control 0x20) cleared, so a few hits kill it |
| Ctrl+F4 | authority: the first tracked boss dies through the game's own defeat (HP 0, `Boss_BeginDefeatSequence` through `defeat_hook`, killer = this player, `MEF_FORCED`); every PC on the place runs its defeat |
| `RF4MP_TEST_INTRO_SKIP=1` | every map-entry scene (type 6 / 15) that spawns event actors runs without its cutscene, also alone (one-game test of §13 boss rooms) |
| `RF4MP_MON_FORCE_MIRROR` | never simulate monsters while another player is on the map (the bot as fake authority) |
| `RF4MP_GI_ECHO` | `mode=local`: every ground item this PC shares gets an echo copy 32 units right (§5 Ground items) |
| `RF4MP_TEST_MODEL=<char>` | apply that character model without storing it (§9) |
| `RF4MP_TEST_SWAP_GENDER` | `mode=local`: when the world becomes ready, re-apply this PC's own character as the other gender (tests the Frey/Lest switch, §6) |
| `RF4MP_LOCKTEST=busy=0x10,frames=1800,delay=20` | a pretend player 3 holds the masked boxes for `frames` after the world is ready; the host's own grants arrive `delay` frames late |
| `RF4MP_LOCKTOAST=1` | also the game's deny pop-up (`Toast_SpawnInstantMessage` +0x4BF20, otherwise only used in a dev-gated path) |
| `RF4MP_EVENTTEST=busy=story\|subev\|scene\|all\|0xKEY,frames=N,delay=N,trace=1` | a pretend player 3 holds those event keys (armed once game flags exist, re-armed after each world reset; frames 0 = never lets go); the host's own requests answered `delay` frames late (exercises parking); `trace=1` logs every scene start and its class |
| `RF4MP_EVENTTOAST=0` | no event toasts |
| `RF4MP_HUD_DEBUG=1` | the HUD's debug overlay and log (§15) |
| `RF4MP_TRACE` | `mode=local`: log the collected world-change sizes |

**Verified in game (2026-10-20):**

- `mode=local`: puppet walk, animation and weapon in hand.
- Host + bot: join, full snapshot, clock deltas, the +500 G gold delta reaching the host, puppet spawn and despawn, shared gold off leaves gold out of the snapshot.
- ImGui panel: renders, and the mouse works (the user clicked it).
- Friendly fire on the echo: hits applied with damage 14-16 and knockback.
- Locks and world refresh installed with no regression in normal play.
- The guest's Frey/Lest switch (`RF4MP_TEST_SWAP_GENDER`); Chipsqueek as the player's model in local mode.
- **QA pass 1** (host + bot, `mode=local`): the nights handshake (host waits in bed, sleeps when the bot is in bed, morning snapshot sent, day 9 → 10 at 6:00); cancel leaves the bed with no night; container lock refusal on the shipping bin with the toast, opening after release; event gating (a map-enter scene refused while held, restarted after release); live crop refresh (debris removed and soil tilled by the bot appear on the host's farm without a reload); shared monsters with the echo (mirrors, hits applied on the authority, kill and despawn); companion copies beside the echo; leaving a map with mirrors and copies present.
- **QA pass 2** (host + bot, `mode=local`): shared monsters v2: mirrors, solid mirrors, adoption (Ctrl+F7) and the pause handoff (Ctrl+F8) PASS. Maze: place keys and an identical layout PASS. Bosses: tracked, mirrored and adopted PASS; the kill is not verified (the echo's hits were rejected). Character models: Clorica, Chipsqueek and Bane Dragon PASS; the F9 combo back to Default PASS. Barn suspension with the bot (`comp`) PASS. Regression including nights PASS. Feeding a mirror was fixed afterwards (984f3c7: the player's interaction volume may record a mirror) but not verified in game. One unexplained game close during a room change in the first run, not reproduced.

**Not yet verified:** two real game instances on two PCs; shared ground items (not run at all yet, also not the echo test); a guest skipping the daily work; clock day jumps; the rider seated on a mount (the test save has no mount); the lock grant delay on a free box; event parking on a guest; a boss kill on a mirror PC; feeding/taming a mirror; the HUD tag placement after the x-mirror fix (the y offset above). Also untested: a guest's character applied from the sidecar in the state-sync build, the host's save writing guest records, `Toast_SpawnInstantMessage` in the field.

## 18. Status and open items

| # | Milestone | State |
|---|---|---|
| S0 | Launcher (`rf4mp.exe`) + mod DLL (`rf4mpdriver.dll`), exe check, tick hook, log, fixes, fault guards | done |
| S1 | UDP transport (`net.c`), UPnP / NAT-PMP | done, unit-tested; UPnP not reachable on the dev VM |
| S2 | State-sync engine + catalogue, per-PC bits | done, unit-tested; verified with the bot |
| S3 | Join: storage redirect, save-folder transfer, options at join, slot check, full snapshot, deltas | done; verified host + bot |
| S4 | Own character on slot 0, payload v3, sidecar, Frey/Lest switch | done; switch verified, sidecar apply not yet verified in this build |
| S5 | Puppets (transform, clips, gender/outfit, held models, carried item, mount seating) | done; verified local + bot (seating not verified) |
| S6 | Shared nights, lone night resync, host day advance, clock rules | done; nights verified (QA 1) |
| S7 | Options + ImGui panel | done; verified |
| S8 | Friendly fire | done; verified on the echo |
| S9 | Container locks | done; refusal verified (QA 1) |
| S10 | World refresh, guest day-work gates, town-event repair, host-arbitrated allocation | done; crop refresh and allocation verified with the bot |
| S11 | HUD: name tags, player list, toasts, names and vitals | done; skeleton tag placement and any-script fonts not yet verified in game |
| S12 | Story-event tokens | done; refusal and restart verified locally (QA 1) |
| S13 | Shared monsters v4 (sticky authority, adoption, handoff, solid mirrors, taming incl. thrown food, maze with numbered runs, bosses incl. defeat routing, grabs, species visuals, boss-room intro skip) | done; v3 verified with the echo (QA 1, QA 2) except boss kill and taming; v4 not yet run |
| S14 | Companion and mount puppets, barn suspension | done; copies and suspension verified |
| S15 | Character models | done; verified locally |
| S16 | Two-PC test | todo |
| S17 | Relay or NAT punch; 3-player test; dedicated server (§19) | todo |
| S18 | Shared ground items (sharing, copies, host-arbitrated pickup, expiry) | built 2026-10-20; first two-PC run 2026-10-20 (sharing and pickups worked; items left on a place diverged, fixed: entries outlive map changes, full-list reconcile after every full snapshot); the fix is not run in game |

**Open items**

1. **Two-PC test**: two real games on two PCs (the VM cannot run two RF4S instances).
2. **Wardrobe in costume:** done (§9 "Outfits in costume"); not verified in game.
3. **Boss kill path:** event bosses (+486 ≥ 0) took no forwarded hit (the puppet attacker was not player-side); fixed with the 0x8000 owner redirect (§10). The QA 2 test boss (207, +486 = −1) was most likely invulnerable (status 0x20) without its event; rejected hits now log their rule, and `RF4MP_TEST_BOSS_HP` / Ctrl+F4 make the kill reachable in one game. Not verified in game.
4. **Thrown-food taming of mirrors:** routed (`MK_TAME`, §10 Taming); not verified in game.
5. **Boss grabs on remote players:** grab-slam forwarded as damage + knockdown + release, Marionetta's carry plays on the victim (§10 Grabs); no grab animation; effect grabs open. Not verified in game.
6. **Story defeats and force-defeat chains:** routed through `defeat_hook` (§10 Defeats); the story defeat scene stays token-gated (one PC, flags synced). Not verified in game.
7. **Mirror visuals for species post-ticks:** 205/206, 222, 237, 246..248, 164/165/249 shown (§10 Species visuals); 241 spike flash, AI-action auras and status effects open.
8. **Maze runs:** numbered per (day, area); entering joins a run another player is on, else a new run (§10 Maze floors). Joining needs two PCs to verify.
9. **Dedicated server** (§19).
10. **Guest save menu:** done (§3 Saving): nothing written locally, the character uploaded, toasts on both sides. Not verified in game.
11. **Actor +496:** done: it is the food buff (with its timer at +528), payload v4 (§6). Not verified in game.
12. Conflict risks of §5: monster_table churn and `npc_26` fixed, classes decided, traffic log added; field_objects collisions and loaded barn actors remain (§5 risks 3, 5).
13. `world.c` checks: done (§5 Live refresh, Day processing): tile links safe, settled map now also waits for main-task work +16, record push recomputes stats, the guest runs the 6:00 farm-monster catch-up, the schedule refresh and the hourly debris roll confirmed. Not verified in game.
14. Puppet: minimap marker done (§7 "Minimap"), not verified in game; markers are Lest/Frey icons, not player-coloured. No face animation to replicate; effect belts left as created.
15. HUD: tags placed from the skeleton (head joint + 0.45, an estimated proportion) and the image placement traced through input (stretch), not through the final draw; needs one `hud_debug` run to confirm the joints lie on the body. Non-Latin names render from Windows fonts (not verified in game).
16. Lock checks: done, verified by code reading (§12 Verified); no change needed.
17. One unexplained game close during a room change (QA 2, first run, not reproduced).
18. `rf4_sys.sav`: sys flags shared (`sys_flags`), medals per player (payload v4), slot rows per PC (§5 System file). `sys_flags` after a guest marriage not verified in game.
19. **Boss-room intro skip** for late joiners (§13 Boss rooms): not verified in game; the action-table wrapping touches 20 op slots for every scene (pass-through unless skipping).
20. **Shared ground items** (§5 Ground items): built, not run in game. To check: the echo test (drop, throw, a crop, a rock; pick up the echo; pick up the original; ten or more items for expiry), then two PCs (both press on one item: one gets it, the other's copy vanishes; leave and come back after more than 30 s, and after a night: the items are on both PCs, none twice; a guest disconnecting with items down; forage on a town or dungeon map picked on each PC, and the same map after a day change while standing on it). Open: items in flight, scripted drops, monster drops (stay per PC).

## 19. Future: dedicated server (after everything runs)

Goal: a CLI server on a VPS, running 24/7, with time stopped while nobody is connected. State sync makes this easier than lockstep did: the host already owns the world, and guests already join late with a full snapshot.

- **Headless host.** RF4S.exe plus the mod in a `mode=server` with no local player and drawing skipped. The game probably still needs a GL context for asset loading: native on a Windows VPS, or Wine plus a virtual display and software GL on Linux. It needs a legitimately owned copy, and the game starts through the Steam API, so Steam runs logged in there (no bypass).
- **Late join.** Already handled: `M_SAVES` at connect, then a full snapshot of the live world after the guest loads. No reload cycle is needed.
- **Slot 0.** Every player is slot 0 on their own PC, so the server's slot 0 has no player behind it. Every real player, the world owner included, would be a guest with a sidecar record (`guest_id` is the identity). Open: what the server's own slot 0 does meanwhile, since the world only ticks in the field.
- **Day work.** The server runs the day processing like any host. Nights already wait only for synced guests.
- **Monsters and events.** Map authority is already per player and not tied to the host; event tokens are host-arbitrated and would stay on the server.
- **Idle.** With no players connected, the server pauses its clock (or does not tick), so the world is frozen.
- **N players.** Peers are host-relayed already. The party array no longer limits players (puppets are outside it); the transport's 3-guest limit, `MAX_PEERS` (4) and the monster code's `MON_PLAYERS` (4) would grow.
- **Keep the door open now:** keep messages host-relayed, keep "hosting machine" separate from "slot-0 player", and keep player identity = guest ID.

## 20. Structures touched

Every RF4S.exe data structure, function and code site the mod uses. Offsets are bytes from the structure start. "→" = pointer. Files are under `src/`.

| Item | RF4S.exe+RVA | Offsets / bytes used | File |
|---|---|---|---|
| **Globals** | | | |
| `g_playerActor[3]` | +0xE15078 | `Actor_t*[3]` inline; [0] = this PC's player, [1..2] companions | mp.c, puppet.c, pvp.c, world.c, monsters.c, companions.c, charmodel.c, hud.cpp |
| party ActorInner array `g_partyInner` | +0xE15090 | `ActorInner_t*[3]`, adjacent to `g_playerActor` (creator's index 3); saved/restored | puppet.c |
| `g_gameMainTask` | +0xE12878 | `Task_t*`; parent of puppets, mirrors, companion puppets; work (+0xB0) +8 bits 1, 4 (transition running), 0x10 (a save was loaded), +16 transition child running | puppet.c, world.c, locks.c, monsters.c, companions.c, events.c, quickjoin.c |
| `g_currentMapTask` | +0xE15188 | non-NULL in the field | mp.c, puppet.c, pvp.c, world.c, monsters.c, companions.c, charmodel.c, hud.cpp |
| `g_currentScene` | +0xE98FA8 | non-NULL in scenes/events; +4 scene type (target pick rule) | mp.c, puppet.c, pvp.c, world.c, monsters.c, companions.c, charmodel.c, events.c, hud.cpp |
| `g_globalGameStateFlags` | +0xE94F6C | u32: 0x8000000 fade, 0x800000 arriving, 0x400000/0x1000 not in game, 0x800 field menu | mp.c, puppet.c, pvp.c, world.c, locks.c, monsters.c, companions.c, charmodel.c, events.c, hud.cpp |
| `g_currentRoomId` | +0x9EC578 | u16 base room id | puppet.c, pvp.c, world.c, monsters.c, companions.c, events.c, hud.cpp |
| `g_inputSuppressedFlag` | +0xE94FD3 | u8 | world.c |
| `g_itemDatabase` | +0xE6EED0 | → pages at +0x00..+0x50 (§5): header +0 → slots, +8 u16 count; slot 48 B: +0..+27 item, +24 kept on deposit, +28 flags | mp.c, locks.c, state_regions.h |
| `g_goldAndMaterials` | +0xE94FA0 | u32 gold, lumber, stone, compost | mp.c, state_regions.h |
| `g_runeMedals` | +0xE704CC | u32, payload v4 | mp.c |
| system buffer flags | +0xE704B0..+0xE704C3 | region `sys_flags` | state_regions.h |
| `g_playerEquipmentBonus` | +0xE7294C | 100-byte player record; +32 equip flags (outfit bits 18..23) | mp.c, puppet.c, charmodel.c |
| `g_saveConfigFlags` | +0xE704B0 | u32 bit 0x40 = Newlywed bank (quick join sets it per the host's bank) | mp.c, quickjoin.c |
| system buffer (`rf4_sys.sav` in memory) | +0xE704A0 | u32 magic `RF4D` (0 = not read yet), u32 crc, 0x2450 bytes; re-read with `rf3BackupLoadJustInit(0)` after a refresh | quickjoin.c |
| `g_saveTaskHandle` | +0xE70478 | `Task_t*`; quick join waits while a save task runs | mp.c, quickjoin.c |
| `g_currentTask` | +0xE159A0 | `Task_t*` whose init/tick runs (+0x20 flags, +0x38 tick) | quickjoin.c |
| `g_fadeTask` | +0xE9E530 | `Task_t*` → work +0x3C bit 2 = the fade has finished | quickjoin.c |
| `g_npcStreamingController` | +0xE12D70 | `Task_t*` → work +0x30 flags (`|= 8` as the load menu) | quickjoin.c |
| title work (`MiniMap_Tick` task work, docs/43 §2) | via the hook's rbx | +0x380 pending screen (qword, 1 = Story submenu), +0x388 re-init byte | quickjoin.c |
| `g_itemDiscoveredBitset` | +0xE94110 | u32 word saved/restored around `Item_SpawnVisualTask` (a puppet's carried item, a ground-item copy) | puppet.c, grounditems.c |
| `g_fMenuTask` | +0xE94FD8 | `Task_t*` (HUD); NULLed during puppet destroy | puppet.c |
| `g_hitTaskScratchState` | +0xE9E778 | +0 pool (256 ptrs), +0x30 u16 count | pvp.c, monsters.c |
| `g_currentMapTiles` | +0xE95D50 | "ffarm" work: +4 displayed field, +72 tile ptrs, +144 soil ptrs, +216 object records, +224 dynamic tiles, +9 count | world.c, state_regions.h |
| `g_mapEntityRegistry_64slots` | +0xE95D60 | 64 × {dword0 item/active/room, dword1 y/x} | world.c, state_regions.h |
| villager / NPC record table (`g_gameGlobalsSlotTable.entries[0]`) | +0xE9C490 | → `NpcFriendshipEntry_t*` [id]; +0x40 actor on this map | world.c, companions.c, state_regions.h |
| `g_farmMonsterMng` | +0xE9ABE0 | → +0 names, +250 count, +252 fodder, +256 11 × slot work* (slot +0 = actor) | world.c, companions.c, state_regions.h |
| `g_MonsterFarmTable` | +0xE98FB0 | 200 × 36 B: +21 home room, +22 current room, +26/+28 x/y, +32 flags (0x1000 used, 0x800, 0x100 party, 0x80 actor here, 0x70 work) | companions.c, state_regions.h |
| npc_bonus records (`g_saveBuffer_npcsBlock`) | +0xE729B0 | 27 × 100 B | world.c, state_regions.h |
| monster_bonus records | +0xE7343C | 200 × 100 B | world.c, state_regions.h |
| request word (`g_npcDailyRequestArray` slot 0) | +0xE9AC50 | u16 bit 0x4 | world.c, state_regions.h |
| `g_gameFlagsBuffer` | +0xE9E4B0 | → header; REG_SUBEV_NOW bit 162 / REG_SUBEV_RSV bit 153, width 9, via `GameFlags_ReadField` | world.c, events.c, state_regions.h |
| `g_calendarTask` | +0xE96008 | `Task_t*` → work +0xB0: +4 minute .. +20 year (written by `clock_write_hook`) | state_regions.h, mp.c |
| `g_weather` | +0xE96010 | → +0x38, +0x40..+0x53, +0x70..+0x77, +0x778, +0x781 | state_regions.h |
| `g_calendarDailyRandomSeed` | +0xE94F98 | u32; keys the maze runs | monsters.c, state_regions.h |
| other shared-world bases | +0xE94F76, +0xE9C498, +0xE90F61, +0xE914FC, +0xE94218, +0xE9E3B0, +0xE9B308, +0xE3CBB7, +0xE9AC52, +0xE98DE4, +0xE9AC08, +0xE9AC10, +0xE9AC28, +0xE9ABF8, +0xE9AC40, +0xE956A0, +0xE92F94, +0xE6F100, +0xE943B4, +0xE98F88, +0xE942AC, +0xE942F4, +0xE956B0 | as in §5 | state_regions.h |
| `g_activeKillAggregateList` | +0xE9ABE8 | → gate_mng work (below); NULL outside a world | monsters.c |
| `g_minimapTask` | +0xE95C50 | → task, work (+0xB0): +52 u8 encounter zone; +56 → 52-byte room records (+4/+8 origin, +28/+32 scale), +72 icon parent task, +80 flags (1 built, 0x400 icons hidden), +168 own icon widget, +920 u8 lerp index | monsters.c, puppet.c |
| `g_shadowTaskWorkBuf` | +0xE95D00 | → "shadow" task work: +0 u16 count (< 32), +0x20 `Actor_t*[32]` (NULL entries skipped); emptied by `ShadowTask_Tick` (class 2), NULL outside a world | puppet.c (`puppet_sync_node`, `puppet_shadow_forget`; used by companions.c, monsters.c) |
| `g_minimapLerpTable` | +0x4C6AC8 | float[], indexed by minimap work +920 | puppet.c |
| `g_encounterArchiveTable` | +0x4DB1E0 | u16 pairs {first room, first Gen archive} per zone | monsters.c |
| `g_currentBossState` | +0xE95CF0 | → "dung" work (below); NULL outside the maze | monsters.c |
| `g_currentBossState_modeFlag` | +0xE95CF8 | u16 dungeon area | monsters.c |
| `g_mmixRandomState` | +0xE980A8 | u64 gameplay LCG, seeded and restored around the maze generator; saved and restored around a ground-item copy's spawn | monsters.c, grounditems.c |
| `g_eventActorMng` | +0xE98E08 | → +32 + 40·i actor*, +1280 u32 count | monsters.c |
| `g_currentSceneContext` | +0xE3CB10 | +0 SceneState (+0xB8 entry-type count, +0xD8 → map bank slot), +8 VM, +0x10 pending pc, +25 interaction id, +56 & 7 op state (ops 375/376), +0x74 control (0x300200), +0x78 aux bit 0, byte 161 bed sequence state | locks.c, sleep.c, events.c |
| `g_gameEventQueue` | +0xE3CCB0 | 32 × 8 B, u16 kind at +0 (0 = empty); head written with kind 14 | events.c |
| `g_currentCameraSettings` | +0xE6E8E8 | GfxCTR camera: +752 view (48 B), +848 projection (64 B) | hud.cpp |
| `CameraState` | +0xE980C0 | +0x10/+0x14 drawn centre Q12 (debug log only) | hud.cpp |
| `g_playerNameBuffer` | +0xE94E60 | char[19] UTF-8 | hud.cpp |
| `g_playerAppearanceCharId` | +0xE9AC38 | u32 the save's appearance change | charmodel.c |
| `g_fileArchivePathTable` | +0x57AD30 | 18,179 × 256 B UTF-16 paths by file index | charmodel.c, puppet.c (via charmodel.c) |
| `"furniture"` task name string | +0x4E5528 | compared with a task's name | world.c |
| pad block | +0xE98D10..+0xE98DD8 | +0x00..+0x0B edges, +0x28 high bits, +0x38 held key bits (`BTN_CANCEL` 0x800), +0x38..+0x4B key/analog/sticks cleared while the panel is open | mp.c, sleep.c |
| `g_lastFrameTime` | +0xDEF550 | double | fixes.c |
| `__imp__Thrd_yield` | +0x443150 | IAT slot called by the cave | fixes.c |
| `SDL_Delay` import thunk | +0x3F9FD6 | called by the cave | fixes.c |
| `g_sceneActionHandlerTable` | +0x4DB790 | slots 204 (+0x4DBDF0), 375 (+0x4DC348), 376 (+0x4DC350), 428 (+0x4DC4F0) | sleep.c, locks.c |
| **Structures** | | | |
| `Task_t` | via the globals | +0x18 → pool (+112 pause level in force, +116 requested; a task ticks while its spawn class ≥ +112; the quick menu requests 3), +0x20 flags (0x100 kill, 0x5000000/0x2000000 spawn class), +0x30 pre-tick, +0x38 tick, +0x40 post-tick, +0x48, +0x50 destroy, +0x58 parent, +0x60 first child, +0x70 next child, +0xB0 work | puppet.c, pvp.c, world.c, monsters.c, companions.c, charmodel.c |
| `Actor_t` (600 B) | via `g_playerActor`, puppets, mirrors | +0x08 char, +0x0C appearance char, +0x10 status flags (0x1 player, 0x2 NPC, 0x4 wild, 0x10 item, 0x100 projectile, 0x200 party/companion, 0x800 boss/chest, 0x4000 riding, 0x8000 ridden, 0x10000 event defeat, 0x10000000 hidden), +0x18 node, +0x20 model, +0x30 hit-stop (2 × u16), +0x38 u16 timer, +0x48 anim-end cb, +0x50 height, +0x54 room, +0x58/+0x5C x/y, +0x60 depth, +0x64 prev x/y/z, +0x70 velocity, +0x7C push drift, +0x88..+0x90 scale, +0x9C facing, +0x9E, +0xA2 tilt, +0xB0, +0xCC/+0xD0 render offsets, +0xE8/+0xF0/+0xF8 hit volumes, +0x108 (264) carried/mount/rider, grabbed actor (grab-slam), owner of a 0x8000 attacker, thrower of an item, +0x110 (272) carrier (carried victim), +0x118 (280) last victim, +0x120 (288) last attacker, +0x128 AI ctx, +0x130 stats, +0x138 skills, +0x1A8 ActorInner, +0x1CC action state / clip ordinal (13 defeat, 14..16 grab-slam, 17/18 carry), +0x17C (380) a thrown item's record, +0x1D0 clip, +0x1D8 model, +0x1E8 (488) outfit, +0x1F0 (496) food buff record, +0x210 (528) food buff timer, +0x220/+0x222/+0x22C bases, +0x238 (568) control flags (0x4 char change pending, 0x20 untouchable, 0x40 skip range cull, 0x80, 0x8000000 Lest, 0x20000000 outside camera range, 0x40000000 dying), +0x23C misc combat flags (0x4 culled, 0x10000 boost), +0x250 signal slot (+160 seat matrix, +196 seat position, +224/+232/+240 models), +0xA4 (164) hit frames, +0x1E6 (486) i16 `Actor_SpawnByCharId` a3 (≥ 0 event-spawned: player-side hits only, event defeat) / farm slot | mp.c, puppet.c, pvp.c, world.c, monsters.c, companions.c, charmodel.c |
| stats block (608 B, actor +0x130) | | +0..+27 live (HP +0, RP +4 Q12, HP max +8, RP max +12), +72 crit, +84 AI script id, +172 status, +178 carried id, +180/+182/+184 held-model ids, +220 sight, +222 FOV, +248/+256/+264 equip tasks, +288..+303 drop ids, +408 accessory record, +416..+515 record (level +440, kill XP / xp +444, equip flags +448) | mp.c, puppet.c, pvp.c, world.c, monsters.c, companions.c, charmodel.c, hud.cpp |
| `ActorInner_t` (0x7D0 B) | actor +0x1A8 | +0x08 slot index, +0x758 action flags (0x40108 input locked), +1280 give/brush target, +1855 watering can | mp.c, puppet.c, hud.cpp |
| scene node / model `GfxCtrNode_t` (actor +0x18 = +0x20 for players) | | +8 flags (bit 0 hidden, bit 1 paused, bit 2 loop, 0x2000 mounted), +80 translation, +96 scale, +128 anchor cb, +136/+144 cbs, +152 owner, +168 clip data, +352 attached, +368 anim object, +376 second anim, +384 rate, +388 previous time, +392 time | puppet.c, monsters.c, companions.c, charmodel.c, hud.cpp |
| anim object | model +368 | +56 → resource (+8 end time float) | charmodel.c |
| equip task work | stats +248/+256/+264 → task | +32 bit 0x20000 forced hidden | puppet.c, charmodel.c |
| hit volume (448 B) | actor +0xE8/+0xF0 | +0 shape/ring index, +4 serial, +8..+0x87 dedup ring, +0x89 priority, +0x8A channel, +0x8B mask, +0x8C flags, +0x90 owner, +0x98/+0xA0 handlers, +0xB0..+0xB4 position, +0x150/+0x152 offsets, +304..+354 AttackInfo | pvp.c, monsters.c |
| ground item actor (`Item_SpawnVisualTask`) | task work | task +0x38 tick (flight `Projectile_TickPhysicsAndLanding`, resting `Actor_TickFlyingProjectile_FallAndLand`, dying `Actor_TickPendingDestroyCountdown`), task +0x50 destroy; actor +0x10 bit 0x10 item, +0x58/+0x5C x/y (tile-snapped on landing), +0x108 carrier / thrower in flight (NULL resting), +380 record (28 B), +580 u32 expiry timer while resting (held at 360 on copies); player: +0x108 carried entity, stats +178 held id, ActorInner +1859 interaction cooldown, +1880 & 0x108 input lock | grounditems.c |
| gate_mng work (0x78 B) | `*g_activeKillAggregateList` | +0/+8 gate behaviour work, +16..+95 10 kill-list actors, +96 u8 cursor, +97 u8 count, +98 u16 spawn request, +100 u32 countdown, +104 task | monsters.c |
| gate behaviour work (0xF0 B) | gate_mng +0/+8 | +0 gate actor, +8 pattern, +12 entry, +0x38..+0x3F wave, +0x40..+0x8F spawn records, +0x90 10 × members, +0xE0..+0xE4 tail (+0xE1 engaged) | monsters.c |
| monster AI ctx | actor +0x128 (script task work) | +0 actor, +8 target, +0x18 leader, +0x28 flags (bit 3 wild) | monsters.c |
| "dung" work (208 B) | `*g_currentBossState` | +0 14 × 10 grid (low nibble type, high nibble doors), +144 u64 layout LCG, +152 u64 run seed, +160 room count Q12, +164 growth/floors, +168 u16 floor, +170, +172/+174 u16 cell x/y, +176 level/final boss, +180/+182 boss | monsters.c |
| Gen archive | `nsFileArchive_Load(id, 2, room, id)` | +8, +12 flags, +24 u32 pattern count, offsets +28.., entry 24 B (u16 kind at +4) | monsters.c |
| `ScriptVMContext_t` | context +8 | +0x20 → bank slot, +0x34 stack top, +0x3C pc, +0x70 state (1 idle, 2 waiting, 4 running, 5 halted), +0x78 countdown, +0x88 `replay_cached` | events.c, sleep.c |
| `MycfBankSlot_t` | vm +0x20 | +0 scene, +8 kind, +0xC bank index, +0x10 buffer, +0x18 size, +0x1C loaded | events.c |
| `rf3NpcParam.bin` (archive 14812) | data + 308·id + 28 | +28 scale, +60 gender, +272 model, +274 clip set | charmodel.c |
| farm tile (64 B) | `g_currentMapTiles` +72 | +0..+11 synced, +8 hits, +16 → object record, +24, +32 sprite (+964 fade bits), +40, +42..+47, +56 | world.c |
| calendar work | `g_calendarTask` +0xB0 | +4..+23 synced; +0x48 / +0xC8 callback tables | mp.c, world.c |
| furniture actor | child of `g_gameMainTask` | +8 item+2048, +88/+92 place, +560 slot | world.c |
| bed op VM | op 204 argument | vm +52 stack top, vm +40 stack, vm +0x88 replay | sleep.c |
| **Functions called** | | | |
| `World_FireTrigger(init)` | +0x87580 | `48 89 5C 24 10 56 48 83 EC 50`; quick join's transition (0 = one is running) | quickjoin.c |
| `rf3BackupLoadJustInit(region)` | +0x80AB0 | 0 = `rf4_sys.sav`, 21..40 = slot; via `load_just_init_hook` for slots | mp.c, quickjoin.c |
| `FadeTask_Init(level, frames, 0)` | +0x241490 | 1.0 / 4 after a load, as the load menu | quickjoin.c |
| `Menu_OpenSaveLoadMenu(1)` | +0x1554C0 | quick join's fallback when the file does not load | quickjoin.c |
| `Calendar_SetAbsoluteDateTimeAndAdvance(u32[6])` | +0x19C1F0 | host: another day | mp.c |
| `Actor_ReapplyEquipmentAndRecomputeStats(actor)` | +0x16CF80 | after the payload apply | mp.c |
| `Actor_RecomputeStats(actor)` | +0xB0180 | `48 8B C4 53 55 41 56 41 57 48 81 EC`; record push | world.c |
| `Player_PostLoadRefreshEquippedSlots(actor)` | +0x16DB40 | HUD icons | mp.c |
| `Player_SetCharacterVariantLestOrFrey(actor, lest, 0)` | +0x166060 | `48 89 6C 24 10 48 89 74 24 18 57 48`; the guest's Frey/Lest | mp.c |
| `Player_CreatePlayerActorTask(parent)` | +0x164980 | `41 56 48 83 EC 40 B2 3E E8 43` | puppet.c |
| `Player_DestroyPlayerActorTask` | +0x164FE0 | `48 89 5C 24 08 57 48 83 EC 20` | puppet.c |
| `Actor_PreTickFrameCleanupAndDecay` | +0x9FC90 | `48 89 5C 24 18 48 89 74 24 20` | puppet.c, companions.c |
| `Actor_SyncSceneNodeTransformAndAnim` | +0xA0F60 | `40 55 56 57 48 8D 6C 24 E0 48` | puppet.c, monsters.c, companions.c |
| `Actor_ShouldDrawShadowThisTick` | +0x17D1C0 | read only: `48 89 5C 24 08 57 48 83 EC 20`, +0x0A `48 8B 1D 2F 8B D1 00` (load of +0xE95D00), +0x19 `66 83 3B 20 73 31` (cap 32), +0x45 `0F B7 03 48 89 7C C3 20 66 FF 03` (append at +0x20) | puppet.c |
| `Actor_ApplyAnimArchiveToWidget` | +0x1B6390 | `48 85 C9 0F 84 6B 03 00 00 55` | puppet.c, monsters.c, companions.c, charmodel.c |
| `nsFileArchive_Load` / `nsFileArchive_Release` | +0x241A50 / +0x241B80 | `48 89 5C 24 08 48 89 6C 24 10` / `40 53 57 41 56 48 83 EC 40 48` | puppet.c, monsters.c, companions.c, charmodel.c |
| `Resource_AttachToTask` | +0x9F100 | `48 89 5C 24 08 48 89 74 24 10`; writes actor +0x1D8, new model and signal slot | puppet.c, companions.c, charmodel.c |
| `Sprite_SpawnFromItemId(parent, args[5], 0)` | +0x2441E0 | `48 89 74 24 10 57 48 83 EC 20 0F BF 81 D0 00 00`; minimap marker widget | puppet.c |
| `UI_SetWidgetPosition(widget, x, y)` | +0x244850 | `48 89 5C 24 08 57 48 83 EC 30 69 D2 B0 04 00 00` | puppet.c |
| `Sprite_RetargetToItemId(widget, icon, 0, 0)` | +0x2442F0 | `48 85 C9 0F 84 4A 04 00 00 55 57 41 54 41 56 48` | puppet.c |
| `Sprite_ResyncZOrder(sprite)` | +0x1BD7C0 | `40 53 48 83 EC 20 83 39 01 48 8B D9` | puppet.c |
| `MiniMap_BuildInitialIcons` / `Minimap_UpdateNpcIcons` / `MiniMap_Render` (read, not called) | +0x139160 / +0x13C680 / +0x13C630 | icon setup, placement transform, minimap destroy | puppet.c |
| `Actor_ApplyNpcOutfitVariant(actor, variant)` | +0xA49B0 | entry detoured (below); the original runs through the trampoline | charmodel.c |
| `Actor_BindMaterialAnimation` (read, not called) | +0x1B6770 | callers checked: no player binder | puppet.c |
| signal slot `rf3CharNodeCallBackSignalSlot` (filled by +0x9E4A0) | actor +0x250 | +0x10 L hand / +0x40 R hand / +0x70 Bip01_Head / +0xA0 pelvis world matrices (48 B, translation floats 9..11), +0xD0/+0xD4/+0xD8/+0xFC i32 bone indices (−1 = the model lacks it, matrix never written), +0x100/+0x101/+0x102 u8 L hand / R hand / head captured; puppet.c writes the hand translations (+0x34, +0x64) of a puppet without hand bones while it holds an item | hud.cpp, puppet.c |
| skeleton instance | model +352 | +32 → bone world matrices (48 B each), +80 u16 count | hud.cpp, puppet.c |
| `Input_ReadTouchStateFromUi` / `Input_TickPadStickPointerAndMotion` / `MCRenderDevice_OpenGL3_setRenderTarget` (read, not called) | +0x3D1670 / +0x1C1780 / +0x281760 | evidence for the HUD's image placement | hud.cpp |
| `Actor_EquipStartingItemByNpcParam` | +0xD4630 | `48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57` | puppet.c, companions.c |
| `Item_SpawnVisualTask` | +0xE9A20 | `40 56 41 56 48 83 EC 28 4C 8B` | puppet.c |
| `Player_AttachHeldItem` (read only, not called) | +0x172170 | sets player +0x108 = item visual, stats +178 = id (1108 for a non-item), slot 0 = the record; the capture mirrors its result | puppet.c |
| `CarriedItem_TickSpriteFollowCarrier` / `Cloth_RenderSegmented` (stored only) | +0xEC520 / +0xEC8E0 | `48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 70 48` / `41 54 41 56 41 57 48 81 EC 00` | puppet.c |
| `Sprite_RecomputeBillboardBasisFromAnchorMatrix` (stored only) | +0xA4FC0 | node +128 of a seated rider (16 bytes checked) | puppet.c |
| `Actor_SpawnAtPos(parent, char, mode, x, y)` | +0x15A4E0 | `40 55 57 48 83 EC 58 48 89 74` | monsters.c, companions.c |
| `Npc_BuildCharNpcActorTask` / `Actor_SpawnByCharId` (checked only) | +0x15B340 / +0x15B510 | its routes for villagers / monsters | companions.c |
| `Actor_DestroyAndFreeResources` | +0x9EDC0 | default task +0x50 (fallback destroy) | monsters.c, companions.c |
| `Combat_ResolveHit` | +0xA2A50 | `48 89 5C 24 18 55 56 57 41 54` | pvp.c, monsters.c |
| `HitTask_RegisterChildTaskInChannels` | +0x243000 | `4C 8B 05 71 B7 C5 00 4C 8B D1` | pvp.c, monsters.c |
| `Action_TriggerAttacker` | +0xB55B0 | `48 89 6C 24 10 48 89 74 24 20` | pvp.c, monsters.c |
| `DamageNumber_Spawn` | +0xB57F0 | `85 D2 0F 84 1A 03 00 00 53 55` | pvp.c, monsters.c |
| `Player_CheckStatusFlag` | +0xB24C0 | `40 53 48 83 EC 20 8B DA 48 85` | pvp.c, monsters.c |
| `Sfx_PlayAtWorldPos` | +0xA4770 | `48 89 5C 24 10 48 89 6C 24 18` | pvp.c, monsters.c |
| `Encounter_TickMonsterSpawnSlots` | +0x1E6240 | `40 56 41 56 48 83 EC 68 33 F6`; gate_mng tick (wrapped by pointer) | monsters.c |
| `Monster_PickClosestVisibleTargetFromParty` | +0x1C6A70 | `40 55 41 55 41 56 41 57 48 83` | monsters.c |
| `Actor_AdvanceLevelByDays` | +0xB32D0 | `66 44 89 44 24 18 48 89 4C 24` | monsters.c |
| `Task_MarkForDestruction` | +0xA17A0 | `48 85 C9 0F 84 A5 00 00 00 53` | world.c, monsters.c, grounditems.c |
| `Actor_OnDefeatedCleanup` | +0xA8E00 | `40 55 53 48 8D 6C 24 D8 48 81` | monsters.c |
| `Actor_TickPendingDestroyCountdown` (compared) | +0xA1850 | `0F B7 41 36 66 85 C0 74 08 66`; dying test | world.c, monsters.c, grounditems.c |
| `Monster_TickExpandThenFadeAwayDeath` (compared) | +0xA97C0 | `40 53 48 83 EC 20 0F B7 81 40` | monsters.c |
| `Monster_DistanceToTarget` / `Math_Atan2_Q12` | +0x23AA70 / +0x1B1900 | `44 8B 01 4C 8B CA 8B 02 C1 F8` / `45 33 D2 85 C9 7E 5E 85 D2 7E` | monsters.c |
| `Monster_PlaySpawnEntryFxAndSfx` | +0x15C970 | `40 53 48 81 EC A0 00 00 00 48` | monsters.c |
| `Npc_FinalizeTeleportAndNotify` | +0x15EB80 | a fresh monster's state tick / anim-end cb (adoption) | monsters.c |
| `MonsterScript_SpawnTaskAndLoadScript` / `MonsterScript_RunnerTick` / `MonsterScript_ResetContextState` | +0x1C6120 / +0x1C65A0 / +0x1C62E0 | AI script (adoption, test boss) | monsters.c |
| `Encounter_SpawnMonsterFromTemplate` | +0x1E5990 | `4C 8B DC 57 41 57 48 83 EC 58`; gate rebuild | monsters.c |
| `Companion_TickAI` | +0x1E7870 | gate behaviour tick (parked / found) | monsters.c |
| `Actor_PostTickEnvironmentalAndStatusDamage` | +0xA0530 | default task +0x40 (restored on adoption) | monsters.c |
| `Actor_CollideAndPushPairApart` | +0xA1AC0 | body +0x98 push handler (solid mirrors, puppet push) | monsters.c |
| `MonsterTame_RollAttemptWithItem` / `MonsterTame_StashRollResultAndBeginReaction` | +0x96F30 / +0x15E770 | taming on the authority / the giver | monsters.c |
| `MonsterFarm_HandlePetInteractionAndRollStatBump` | +0x1E3FC0 | petting | monsters.c |
| `Player_HitCb_TrackNearestInteractTarget` (compared) | +0x1675B0 | interaction volume handler | monsters.c |
| `Dungeon_GenerateLayoutAndSelectBoss` | +0x17B750 | `4C 8B DC 53 41 54 48 81 EC 88`; wrapped | monsters.c |
| `Boss_BeginDefeatSequence` | +0xA8020 | `40 53 56 57 48 83 EC 20 48 8B` | monsters.c |
| `Monster_TickBossDefeatExplosionSequence` (compared) | +0xA8790 | `40 56 48 83 EC 50 8B 51 08 48`; explosion vs story path | monsters.c |
| `Actor_TickGrabSlamAndThrow` (compared) | +0x161E10 | `48 89 6C 24 20 56 48 81 EC A0`; grabber tick (victim +264) | monsters.c |
| `Actor_TickWhileCarriedByMount` (compared) | +0xAA1C0 | `48 83 EC 38 48 8B 91 10 01 00`; carried victim's tick (carrier +272) | monsters.c |
| `Boss_TickProgressiveDamageOrDeathSequenceWithSfx` (compared) | +0x162750 | `48 89 5C 24 08 57 48 83 EC 20`; 205/206 post-tick | monsters.c |
| 222 post-tick (compared) | +0x8EB50 | `48 89 5C 24 08 57 48 83 EC 20`; bone parts | monsters.c |
| `Actor_TickMultiPartCreature_EaseFour4PartRgbTowardTargetsAndWriteToSprite` (compared) | +0x94DC0 | `48 89 5C 24 10 57 48 81 EC E0`; 246..248 tints | monsters.c |
| `Actor_TickFlyingCreature_AltitudeTintAndTiltCollisionAndWingflapSfx` (compared) | +0x92520 | `48 89 5C 24 08 57 48 83 EC 20`; 237 | monsters.c |
| `Actor_PostTickEnvAndSetSpriteMotionFlagFromVelocityX` (compared) | +0x162B50 | `40 53 48 83 EC 20 48 8B D9 E8`; 164/165/249 | monsters.c |
| `N3DAnimationObject_RefreshCurrentTimeFromVtable` | +0x3C5F40 | `40 53 48 83 EC 20 F3 0F 10 51`; 205/206 phase on a mirror | monsters.c |
| `InventorySlot_ShiftAndDecChargesU5` | +0x46170 | `48 89 5C 24 08 0F B6 DA 4C 8B`; thrown food at a mirror | monsters.c |
| `ItemDrop_SpawnInWorld(record, x, y, exact)` | +0xE9840 | `40 53 55 56 48 83 EC 30 41 0F B6 D9 41 8B F0 8B`; a ground-item copy (exact = 1) | grounditems.c |
| `Player_PickUpOrCarry(player, item)` | +0x1720E0 | `48 89 5C 24 08 57 48 83 EC 20 48 8B F9 48 8B DA`; a granted pickup on a guest | grounditems.c |
| `j_Actor_DestroyAndFreeResources` | +0xE9E30 | `E9 8B 4F FB FF`; an item task's destroy, called by the destroy wrapper | grounditems.c |
| `Actor_TickFlyingProjectile_FallAndLand` / `Projectile_TickPhysicsAndLanding` (compared) | +0xEA5C0 / +0xEB040 | `40 53 48 81 EC A0 00 00 00 48 8B 05` / `40 53 57 41 57 48 81 EC 90 01 00 00`; resting / in flight | grounditems.c |
| `Player_TickIdle` / `Player_TickMovementStep` / `Player_TickHoldingItem` (compared) | +0x1701A0 / +0x171010 / +0x1725C0 | `48 89 5C 24 18 57 48 83 EC 20` / `48 89 5C 24 10 48 89 6C 24 18` / `40 53 48 83 EC 20 8B 91 58 01`; the states a granted pickup starts from | grounditems.c |
| 222 part table | +0x4BB790 | u8[14] mesh indices (data, read) | monsters.c |
| script op handlers 2, 4, 110, 125, 129, 142, 145, 149, 152, 160, 162, 164, 169, 190, 195, 197, 387, 496, 498, 502 | +0x1FAB50, +0x1FABC0, +0x1FCF20, +0x1FBFA0, +0x1FC6D0, +0x204510, +0x204A00, +0x204C50, +0x204F70, +0x214390, +0x214960, +0x214BC0, +0x215930, +0x20B830, +0x20BE50, +0x20BF20, +0x21A680, +0x201F50, +0x2024E0, +0x202EE0 | the originals the boss-intro wrappers call | events.c |
| `Dungeon_BeginArea` / `Actor_BeginHoleFallWarp` | +0x17AED0 / +0xAAB40 | test warp only | monsters.c |
| `Player_TransformToCharacterById` | +0x165EB0 | `48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 0F` | charmodel.c |
| `Player_PostTick_StatusDamageAndFloatingWidget` | +0x165D10 | `48 89 5C 24 18 57 48 83 EC 20 48 8B B9 A8 01 00`; wrapped by pointer | charmodel.c |
| `Player_StartAnimSequence(actor, ordinal)` | +0x9F680 | `48 89 5C 24 08 57 48 83 EC 20 48 8B`; binds +0x222 + ordinal − 1 into +0x1D0 | charmodel.c |
| NpcInfoApi pointers `Companion_SpawnCharByIdAndVariant_fp` / `g_sprite_SetPosition_vfn` | +0xE6EC38 / +0xE6EC40 | → `Actor_SpawnByCharIdWithVariantAndScale` +0x37350 / `Character_TickPose3DPreview_Wrapper` +0x376A0 (read, called through) | charmodel.c |
| `Sprite_Tick3DAnimations_Type1` / `Actor_FreeAnimObject` | +0x1BAD90 / +0x1B6710 | monster clip sample / free | charmodel.c |
| `Text_LoadStringFromArchive` / `Memory_Free` | +0x232290 / +0x1B1410 | `48 89 5C 24 10 48 89 6C 24 18 57 48` / `48 89 5C 24 08 48 89 54 24 10 57 48`; map and character names | hud.cpp, charmodel.c |
| `NpcAi_StartEventScriptAtPc` / `NpcAi_StepScriptActionStateMachine` | +0x1F60C0 / +0x23FAB0 | the two scene-start funnels (originals called) | events.c |
| `MycfBankSlot_LoadBank` | +0x23F9C0 | deferred map scene | events.c |
| `Inventory_AddItemToPage` | +0x46640 | host deposits | locks.c |
| `Item_PackSlotFields` | +0x41C10 | guest clears its hand | locks.c |
| `Toast_SpawnInstantMessage` | +0x4BF20 | deny toast (optional), event toast fallback | locks.c, events.c |
| `FarmTile_DestroyAndClear` | +0x190BD0 | | world.c |
| `FarmTile_QueueSpriteForDeferredRelease` | +0x1905A0 | | world.c |
| `Crop_FinalizeTickResolve` / `Crop_FinalizeWriteState` | +0x190C00 / +0x1908C0 | | world.c |
| `MapEntity_RecomputeTileLink` | +0x190190 | | world.c |
| `TileObject_SpawnFurnitureVisualTask` | +0x191670 | | world.c |
| `Effect_SpawnSixRandomScatteredDirtCloudsAroundActor` | +0x191F30 | | world.c |
| `Day_RefreshNpcSchedules` | +0x226B40 | | world.c |
| `Sleep_RestPlayerAndVillagers` | +0x1679F0 | guest's part of the day | world.c |
| `GameFlags_ReadField` | +0x1D74B0 | | world.c, events.c |
| `Map_PopulateEntitySlot` / `Tile_GetAttrAt` | +0x1876F0 / +0x1933D0 | guest tilling | world.c |
| `Crop_AdvanceAllTilesForSleep`, `Calendar_OnDayBoundary_RefreshMonsterFarm`, `Map_RollAndRespawnDaily` (compared) | +0x185F50, +0x1808D0, +0x184DF0 | callbacks skipped on guests | world.c |
| **Code sites hooked or patched** | | | |
| frame input poll in `Engine_TickFrame_WithPacing` | +0x89587 (E8 → `Input_TickPadStickPointerAndMotion` +0x1C1780) | tick hook | mp.c |
| save apply | +0x83DB6 E8, +0x82478 E9, +0x1549FE E8 (→ `rf3BackupLoadDataApply` +0x7F770) | world loaded; returns the original value | mp.c |
| title boot task init | `lea rdx` at +0x829A1 (→ `Boot_TitleMode_FlagWorldResetPlayer` +0x82A10) | thunk clears world loaded | mp.c |
| slot load | +0x157FB5 (E8 `rf3BackupLoadJustInit` +0x80AB0), +0x157F35 (E8 `rf3BackupContinueJustInit` +0x81010) | slot file + sidecar read | mp.c |
| title Story Mode | +0x13EE33 in `TitleMenu_Tick` (`48 C7 83 80 03 00 00 01 00 00 00` → E8 thunk + 6-byte nop), guest only | quick join, else the original write | quickjoin.c |
| slot save | +0x157A70 (E8 `rf3BackupSaveInit` +0x80630) | sidecar write / guest upload / costume outfit | mp.c |
| sys save | +0x1580EA (E8 `rf3BackupSaveInit` +0x80630) | a guest skips the `rf4_sys.sav` write | mp.c |
| shipping | +0x85710 (E8 in `Calendar_TimeAdvance`), +0x1EF780 (E8 in `Player_SleepInBed`) → `ShippingBin_ProcessOvernight` +0x5F000 | guest returns 0 | mp.c |
| save folder | the 16 E8 calls of `MageEngine_GetStoragePath` +0x254D90 (§3 Join); engine +0x1F8 cached folder | storage redirect / `storage` | mp.c |
| loose-file index | +0x26E999 (E8 `MFFileSystemExtension_Standard` vslot 78 +0x279C30), vtable slot +0x453C10 (8-byte pointer, expected +0x279C30), guest only | host's shared files in the index | sharedfiles.c |
| `SDL2!SDL_GL_SwapWindow`, `SDL2!SDL_PollEvent` | import table | panel and HUD draw / input swallow | overlay.cpp |
| op 204 slot | +0x4DBDF0 (8-byte pointer, expected `Bed_TickSleepSequence` +0x205CC0) | bed waits | sleep.c |
| overnight | +0x205E58, +0x206633 (E8 → `Player_SleepInBed` +0x1EF6E0) | night begin/end | sleep.c |
| op 375 / 376 / 428 slots | +0x4DC348 (→ +0x211AF0), +0x4DC350 (→ +0x211C20), +0x4DC4F0 (→ +0x20FEC0) | box open / quest take | locks.c |
| `Inventory_CollectAllPages` callers | +0x47521, +0x477A5, +0x54AC3, +0x55382, +0x702CF, +0x72B36, +0x73CC1, +0x73DCB, +0x757D3, +0x77E90, +0x78342, +0x78835, +0x79350 (E8 → +0x48900) | hide boxes not held | locks.c |
| deposits in `Item_UseOrGiveToActor` (+0x1F9BD0) | +0x1F9E2D, +0x1FA06A, +0x1FA117, +0x1FA177, +0x1FA22A (E8 → `Inventory_AddItemToPage` +0x46640) | host-run deposits | locks.c |
| pair handler call in `Hit_InvokePairHandlersAndRecordRecentHitId` | +0x2440BC, 17 B: `48 8B 83 98 00 00 00 48 85 C0 74 0D 48 8B CB FF D0` → `48 8B CB 48 8B D7 E8 <thunk> 66 0F 1F 44 00 00` | `pvp_pair_cb` (+ the monsters callback) | pvp.c, monsters.c |
| `Day_OnAdvance` calls | +0x85815 (`Calendar_TimeAdvance`), +0x85D54, +0x85D6C (`Save_SnapshotCalendarAndFriendship`) (E8 → +0x85A60) | guest skip / host day notice | world.c |
| calendar callback calls in `Calendar_FastForwardForSleep` | +0x19BF28 (6:00), +0x19BF49 (hourly): `48 8B 4F 08 FF D0` → `E8 thunk; 90` | callback gate | world.c |
| tilling | +0x189FEB (E8 → `Map_ForceSpawnAtFirstFreeSlot` +0x1878A0 in `Tool_TillGroundAndSpawnSoilTile88`) | guest takes a pooled tile | world.c |
| daily debris | +0x186C7A (E8 → +0x1878A0 in `Map_SpawnDailyRandomEntities`) | host skips reserved tiles | world.c |
| furniture registry | +0x21AE07 (`Script_VMOp_TryGiveTileObjectAndPlayDrop`), +0x22913D (`Marriage_FinalizeOnceAndBroadcastWedding`) (E8 → `TileObject_AddToActiveTableAtTile` +0x191360) | pooled registry slots | world.c |
| object records | +0x140017 E8 (`Map_SpawnAllEntities`), +0x15250B E9 (`Sprite_PlaceFromTransformStruct`), +0x21406E E8 (`ScriptVMOp_SpawnMapEntityByTypeIdDispatchTable`) (→ `Map_HandleSpecialTriggerEntity` +0x187A00) | room-hashed start | world.c |
| farm-monster tool hit | +0x1807EB (E8 → `TileObject_ApplyToolHit` +0x18A7D0) | guest returns 0 | world.c |
| weather field effects | +0x19D9C5 (`Weather_TimeAndWindTick`), +0x19E015 (`WeatherTask_Tick`) (E8 → +0x19E780) | guest skips | world.c |
| monster target pick in `Monster_TickValidateOrAcquireTarget` | +0x1CA6E7 (`E8 84 C3 FF FF`), +0x1CA7E5 (`E8 86 C2 FF FF`) (→ +0x1C6A70) | puppets as targets | monsters.c |
| tame roll | +0x166E0F (`Player_TickFieldInteraction`), +0xA43DB (`Combat_IsImmuneToHit`) (E8 → +0x96F30) | a mirror's tame goes to the authority | monsters.c |
| petting | +0x174EBD (E8 → +0x1E3FC0 in `Player_TickBrushOrShearPet`) | same | monsters.c |
| maze generator | +0x17B4A5 (`Dungeon_SpawnTaskAndInitForArea`), +0x1409D0 (`Scene_FinalizeMajorTransition`) (E8 → +0x17B750) | agreed run, deterministic generator | monsters.c |
| boss defeat | +0xA76F6 (`Actor_OnHitDispatchKnockbackOrDefeat`), +0xA7F01 (`Actor_TickKnockdownRecover`) (E9 tail jumps → `Boss_BeginDefeatSequence` +0xA8020) | `defeat_hook`: KILL at the defeat, story and chain defeats; returns the original's value | monsters.c |
| script op slots 2, 4, 110, 125, 129, 142, 145, 149, 152, 160, 162, 164, 169, 190, 195, 197, 387, 496, 498, 502 | action table +0x4DB790 + 8 · op (8-byte pointers, each checked against the handler above) | boss-room intro skip (pass-through unless skipping) | events.c |
| scene kick-off | +0x1EEFAF, +0x1F211B, +0x1F2DBB, +0x1F32BD, +0x1F372D, +0x1F3950, +0x1F512D, +0x1F6186, +0x1F7541 (E8 → +0x23FAB0) | `kick_hook` | events.c |
| scene start | +0x1F05F6, +0x1F08E2, +0x1F1C7F, +0x1F1F82, +0x1F23C0, +0x1F26CD, +0x1F2873, +0x1F2927, +0x1F2A45, +0x1F2B16, +0x1F2BE8, +0x1F2ED2, +0x1F30B4, +0x1F33A4, +0x1F3417, +0x1F34D6, +0x1F3570, +0x1F37C6, +0x1F3B5D, +0x1F3D53, +0x1F6BE4, +0x1F6CD7, +0x1F702E, +0x1F7143, +0x1F7250, +0x1F735E, +0x1F73DE, +0x1F744F (E8 → +0x1F60C0) | `start_hook` | events.c |
| `Actor_ApplyNpcOutfitVariant` entry | +0xA49B0, 16 B checked `48 89 5C 24 10 48 89 6C 24 18 48 89 74 24 20 57`; first 5 → `E9` thunk, trampoline `48 89 5C 24 10` + jump to +0xA49B5 | outfits in costume | charmodel.c |
| its attach call | +0xA4AE8 (E8 → `Resource_AttachToTask` +0x9F100) | suppressed during the real-character run | charmodel.c |
| camp menu figure spawn | +0x23569 `FF 15 C9 B6 E4 00` (call [+0xE6EC38]) → `E8` thunk → `cm_figure_spawn` + `90` | costume on the Equipment-tab figure | charmodel.c |
| camp menu figure tick | +0x2268B `FF 15 AF C5 E4 00` (call [+0xE6EC40]) → `E8` register-keeping thunk + `90`, then jmp [+0xE6EC40] | own-rig wait clip, held items hidden | charmodel.c |
| frame limiter | +0x1A7C0 `FF 15` call → cave (loop +0x1A794, 94 B checked) | every mode | fixes.c |
| ground-item pickup | +0x1673BB (`E8 20 AD 00 00` → `Player_PickUpOrCarry` +0x1720E0 in `Player_TickFieldInteraction`) | `pickup_hook`: host-arbitrated pickup of a shared item | grounditems.c |
| ground-item drops | +0x1864B1, +0x1866A8, +0x18AE64, +0x18B259, +0x18B2AA, +0x18B449, +0x18B50B, +0x18B923, +0x18BB68, +0x18BD68, +0x18BF6E, +0x18BFC3, +0x16652C, +0x16670C, +0x167E0F, +0x167E97, +0x167F68, +0x167FAF, +0x1722AC, +0x1E3CD6, +0x1E3F27 (E8 → `ItemDrop_SpawnInWorld` +0xE9840) | `drop_hook`: the item is watched until it rests, then shared | grounditems.c |
| Return to Title fix | +0x157D84 `E8 B7 D4 FF FF` → NOP | every mode | fixes.c |
| **Runtime pointer swaps (no code bytes)** | | | |
| gate_mng task +0x38 | `Encounter_TickMonsterSpawnSlots` → `gate_tick` | spawn request withheld on non-authorities | monsters.c |
| mirror / demoted monster tasks | +0x38, +0x40, +0x50, actor +0x48; parked script / behaviour task +0x38 | inert mirrors | monsters.c |
| tracked boss task +0x50 | destroy wrapper | boss lifetime | monsters.c |
| tracked ground-item tasks +0x50 | `j_Actor_DestroyAndFreeResources` → `item_destroy_hook` (forget, then the original) | item lifetime | grounditems.c |
| companion puppet tasks; suspended barn actors | +0x30/+0x38/+0x40/+0x50, actor +0x48 | inert copies / suspension | companions.c |
| this PC's player task +0x40 | `Player_PostTick_StatusDamageAndFloatingWidget` → `cm_posttick` (own-rig costume only) | monster clip remap | charmodel.c |
