# Container locks (`src/locks.c`)

> **Purpose.** Stop item duplication and loss when two players use the same shared box. A box can be open on one PC at a time.
> **Verified** 2026-10-20 against the RF4S.exe IDB (read-only). Every RVA below was read there: the script-op table, both OpenMenu ops, `World_DispatchInteractionEvent`, `Script_DispatchAction`, the storage and craft-station tasks, `Inventory_CollectAllPages` and all 13 of its call sites, `Item_UseOrGiveToActor` and its 5 deposit calls, and `Script_VMOp_TakeItemFromAnyContainer`. The OpenMenu ids match docs/21. `cl /W4 /WX /c` compiles clean.
> **Status.** Written, not integrated, not run in the game. The deny toast is off by default until it has been tried (see §7).

## 1. How the game opens a box

Every box screen and every craft station opens the same way. A furniture script runs **op 375** `TriggerWorldInteractionAction(id)`, or **op 376** for the calendar variant. The op writes the id to `g_currentSceneContext +25` and calls `World_DispatchInteractionEvent` (+0x1F75B0). That function maps the id to a trigger and calls `World_FireTrigger` (+0x87580), which sets GSF 0x800 and starts the menu transition. The trigger runs `Script_RunAction(n)`, and then `Script_DispatchAction` (+0x4CCF0) spawns the screen:

| OpenMenu id | Trigger | Screen | Box (page index) |
|---:|---|---|---|
| 23 | `Trigger_ScriptAction_01` | `rf4Storage`, right page 3 | fridge |
| 12 | `_02` | page 4 | storage chest |
| 45 | `_03` | page 5 (rune page on the left) | bookshelf |
| 54 | `_04` | page 6 | weapon rack |
| 55 | `_05` | page 7 | wardrobe |
| 56 | `_06` | page 8 | tool box |
| 53 | `_07` | page 9 | shipping bin |
| 74 | `_08` | page 10 | shop box |
| 14, 16-22, 58-73 | `_32` .. `_55` | `CraftStationMenuTask` | every box in `Inventory_CollectAllPages` |

`rf4Storage` work +1204 is the left page type, and +1208 is the right page type. The right page type is the page index under `*g_itemDatabase` (`Inventory_GetContainerByTypeId` +0x6BE60).

No other code reaches these triggers. Each `Trigger_ScriptAction_NN` has exactly one reference, from `World_DispatchInteractionEvent`, and only ops 375 and 376 call that function. The bag button and `Player_OpenMenuByKind` only fire trigger 30 (bag/camp) or the save, calendar and quest screens.

**Op return contract** (`SceneAction_DispatchTableWithCleanup` +0x1F4AC0 tail-jumps to the slot): 1 means "not done, run me again next frame", and 0 means done, so the script moves on. Op 375 itself returns 1 while `World_DispatchInteractionEvent` returns 0, for example while the dialogue box is still closing. Waiting inside the op is therefore something the game already does.

## 2. Latency choice: (c), the open waits in the script

Op 375 is replaced through its table slot. When the box is not yet held, the replacement sends the request and returns 1 without calling the original. The script waits, and the game keeps ticking. The original op runs only once the grant arrives. On the host the grant is immediate. On a guest it takes one round trip plus 10 frames.

The other options were rejected:
- **(a)** opens before the answer. A denial would have to close a screen the player may already have changed.
- **(b)** makes the player press twice.

The denial path returns 0 from the op without calling the original. The script continues as if the interaction ended, nothing is spawned, and no transition starts.

The original op only writes +25 and dispatches when the state bits at +56 are 0. The hook therefore leaves the op untouched once +56 & 7 is non-zero (the pending branch).

## 3. Hooks

| Site (RVA) | Kind | Expected | Replaced by | Why |
|---|---|---|---|---|
| +0x4DC348 | 8-byte pointer, slot 375 of `g_sceneActionHandlerTable` (+0x4DB790) | image + 0x211AF0 (`Script_VMOp_TriggerWorldInteractionAction`) | `open_menu_hook` | box screens and craft stations (id = token idx-3) |
| +0x4DC350 | slot 376 | image + 0x211C20 (`Script_VMOp_BeginCalendarContextualInteraction`) | `cal_menu_hook` | the same dispatcher, id = token idx-5; shipped scripts use it for shops, but it can carry any id |
| +0x4DC4F0 | slot 428 | image + 0x20FEC0 (`Script_VMOp_TakeItemFromAnyContainer`) | `take_any_hook` | quest/request item takes scan storage, weapon rack, wardrobe, tool box, shipping bin, fridge and bookshelf |
| +0x47521, +0x477A5, +0x54AC3, +0x55382, +0x702CF, +0x72B36, +0x73CC1, +0x73DCB, +0x757D3, +0x77E90, +0x78342, +0x78835, +0x79350 | E8 call | `Inventory_CollectAllPages` +0x48900 | `collect_hook` | removes boxes this PC does not hold. Covers crafting/cooking ingredients and returns, and the bag-full fallback of `Inventory_TrySwapOrMoveSlot` (unequipping with a full bag can put the item in a box) |
| +0x1F9E2D (shipping bin), +0x1FA06A (shop box), +0x1FA117 (storage), +0x1FA177 (fridge), +0x1FA22A (tool box/wardrobe/bookshelf/weapon rack; page in rdx) | E8 call in `Item_UseOrGiveToActor` +0x1F9BD0 | `Inventory_AddItemToPage` +0x46640 | `deposit_hook` | "throw the held item at a box" deposits |

Functions that are called but not hooked: `Item_PackSlotFields` +0x41C10 (clears a slot the way a successful add does) and `Toast_SpawnInstantMessage` +0x4BF20 (the deny message).

The table slots are absolute pointers. `patch_bytes` compares them against `g_base + RVA`, so a rebased image still matches.

## 4. Flow

**Lock table (host).** `s_owner[page]` holds the player that owns each box (0 = host, 1..3 = guests, -1 = free). The host's own requests call `locks_host_handle(0, …)` directly.
- `LK_ACQUIRE` is all or nothing (box screens, op 428).
- `LK_ACQUIRE_ANY` grants the free subset (craft stations).

**Opening a box (op 375/376).**
1. If +56 & 7 is non-zero, or the id is not a box or a station, the original op runs.
2. Otherwise `acquire_step` sends `MsgLock{seq, op, mask}` once, and the op returns 1 until the reply arrives.
3. **Granted:** the original op runs. Once it dispatches (+56 & 7 becomes non-zero), the session switches to "menu".
4. **Refused, or no answer within 180 frames:** the toast "Someone else is using this." shows, and the op returns 0.
5. **Craft station with only part of the boxes granted:** it opens anyway, with the toast "Some storage is in use by someone else." The `collect_hook` hides the missing boxes, so their tabs are missing and their items cannot be used.

**Closing.** `locks_tick` watches GSF 0x800 (`GSF_FIELD_MENU`). `World_FireTrigger` sets it. `Game_TickAfterFadeOutInitTwinFadeInAndInterrupt` (+0x87D16) clears it after the screen's return fade; that is the only direct `and` on the flag word that clears 0x800. Clears done through a register were not searched. After 10 clear frames the boxes are released.

A release goes out 10 frames after the close, which is longer than the 6-frame delta period. The last item changes therefore travel ahead of the release on the same ordered channel. A grant from the host goes out 10 frames after it is decided, so the requester first receives the host's latest deltas, including the contents the previous holder just wrote. A denial goes out at once.

**Op 428 (take items for a quest).** It acquires every shared box except the shop box, all or nothing, then runs the original and releases. When refused, it keeps waiting and asks again every 30 frames, with one toast "Waiting for someone to close their storage." It cannot be skipped: the script would pay the reward without taking the items. The op is single-frame and always returns 0.

**Deposits (thrown at a box).** These never wait and are never refused.
- **Guest:** sends `MsgDeposit{container, item[28]}` to the host and clears the hand as a full success does (`Item_PackSlotFields(slot, 0, 0, 0)`, slot +24 kept). The box contents come back through the region sync.
- **Host:** applies a deposit at once with `Inventory_AddItemToPage`, unless another player holds that box. In that case it queues the deposit (up to 128) and applies it in `locks_tick` when the box is released.
- **Box full:** whatever does not fit goes back in `M_DEPOSITBACK` and into the depositor's bag. Anything left after that is logged as lost.

**Players leaving.** `locks_player_left(peer)` frees the leaving player's boxes and drops replies queued for them. Deposits they queued are kept, because the items already left their hand. `locks_reset()` drops everything on a world unload or when the session ends.

**No session.** A guest with no session passes everything straight through. The host keeps its table even when alone: grants are instant, and the filters and deposit forwarding are off. That way a guest who joins while the host is in a box finds that box locked.

## 5. Shipping bin: locked

The shipping bin uses the lock.
- **Menu:** the bin's screen (id 53) is a normal box screen, and two screens on the same bin can take the same stack twice or fill the same empty slot twice.
- **Throwing items in** (the common action) does not use the lock, because it never needs one. The host performs every deposit, so the slot choice happens in one place and two deposits can never overwrite each other. A deposit made while someone has the bin screen open is applied when they close it.

## 6. Messages (add to proto.h)

They live in `locks.h` for now. If you move them into proto.h, delete them there. Bump `PROTO` to 6.

```c
enum { M_LOCK = 16, M_LOCKREPLY, M_DEPOSIT, M_DEPOSITBACK };   /* clear of 1..8 and of pvp's next ids */
enum { LK_RELEASE = 0, LK_ACQUIRE = 1, LK_ACQUIRE_ANY = 2 };
#pragma pack(push, 1)
typedef struct { uint8_t type; uint8_t seq; uint8_t op; uint16_t mask; } MsgLock;               /* guest -> host */
typedef struct { uint8_t type; uint8_t seq; uint16_t mask; uint16_t granted; } MsgLockReply;   /* host -> guest */
typedef struct { uint8_t type; uint8_t container; uint8_t item[28]; } MsgDeposit;               /* M_DEPOSIT up, M_DEPOSITBACK down */
#pragma pack(pop)
```

`mask` bit = 1 << page index (3 fridge … 10 shop box). Everything goes on the reliable channel.

### mp.c integration

1. `#include "locks.h"`. Call `locks_install();` in `mp_init` after the other hooks.
2. Add the transport:
   ```c
   void mp_lock_send(int peer, const void *msg, int len) { send_to(peer, 1, msg, len); }
   ```
3. Message handling: at the top of `handle_msg`, add `if (locks_on_message(peer, msg, len)) return;`.
4. Ticking: call `locks_tick();` every frame after `pump_network()` in `session_frame`, and in `local_frame` too, for the single-instance test.
5. Host: call `locks_player_left(i)` on `NET_EV_DISCONNECT`, and on `M_LOADED` (the guest went to the title or reloaded).
6. Call `locks_reset();` when `world_ready()` drops, and on the guest when the host leaves (both the disconnect and Shift+F10).
7. Optional: show `locks_held()` in the overlay.

## 7. Uncertain: test these first

1. **Op return contract on the deny path.** Returning 0 from op 375 without dispatching should end the interaction cleanly. Check that the player can walk afterwards and that the furniture can be used again.
2. **The wait.** Returning 1 for several frames before the original runs: the script should simply pause. Use `delay=` in the recipe to see it.
3. **The toast** (`RF4MP_LOCKTOAST=1`). The game only uses `Toast_SpawnInstantMessage` inside the dev-gated shipment-report reset. It is parented to `g_gameMainTask` here, and nobody knows yet whether its window frame and font draw in the field. It might draw nothing, or crash. If it fails, leave it off; the refusal still works and is logged.
4. **Close detection.** Check that GSF 0x800 stays set for the whole screen and drops only on the return. The log shows the release; it must not appear while the screen is still open.
5. **Deposits on the host while a box is held:** queued, then applied on release. Throwing into a full box on a guest should put the item back in the bag.
6. **Behaviour change in a session:** unequipping with a full bag no longer falls back into the boxes, because the camp menu holds no box. Crafting sees only the boxes it got.

## 8. Single-instance test recipe (`mode=local`)

Set the environment before starting RF4S. The knobs are read once at install.

```
set RF4MP_LOCKTEST=busy=0x10,frames=1800,delay=20
set RF4MP_LOCKTOAST=1
```

- `busy=0x10`: a pretend player 3 holds the storage chest (bit 4) for 1800 frames (30 s) after the world loads. While `busy` is set, `others()` is true, so the filters and the deposit queue are active.
- `delay=20`: the host's own grants arrive 20 frames late, like a guest's.

Steps:
1. Load a save in the house. In `rf4mp_local.log`, look for `locks installed` and `locks test: player 3 holds boxes 010`.
2. Open the **storage chest** within 30 s. Expected: a short pause, then the menu does not open, and the log shows `locks: Someone else is using this.` (plus the toast, if it draws). Walk away and open it again to check that control returned.
3. Open the **fridge**. Expected: a 20-frame pause, then it opens. Close it, and about 10 frames after the fade-in the lock is released (`locks_held()` is 0, or add a log line).
4. Use a **cooking or crafting station**. Expected: the toast about storage in use, and the station opens without the storage tab.
5. **Throw** a held item at the storage chest. The item leaves your hand and does not appear in storage. After the 30 s are up (`player 3 released boxes 010`), it is in storage.
6. To exercise op 428, complete a request that takes items while the chest is held: the script waits until the release.
7. Without the env vars (and with no guest), nothing changes: every box and station opens at once.

Two-PC checks, once integrated:
- Both players open the same chest. The second one is refused.
- One player is in the chest and the other cooks. The cook's station has no storage tab.
- Both throw into the bin at the same moment. Both items arrive.
- A guest leaves while in the chest. The host can open it at once.

## 9. Related findings (not fixed here)

- **Farm monsters and companions ship into the bin on every PC.** `FarmMonster_TickFieldSweepToolUse` (+0x180090) writes bin slots directly. `TileObject_ApplyToolHit` (+0x18A7D0) and `Tile_ResolvePickupAndAwardItem_FishingAndGeneric` (+0x1893D0) add produce and lumber to the bin when a monster or villager harvests and no silo is built. Monster AI is local on every PC (v1), so each PC harvests the same shared crop tiles and ships the produce again. That duplication is not a locking problem: guests should skip that field work, as they skip `ShippingBin_ProcessOvernight`.
- **Check, then take.** A quest script that counts items in all boxes and then takes them with op 428 can lose the race to another player, who empties the box between the two ops. Op 428 then takes fewer items than the script checked for. This is rare, and op 428 holding the lock narrows it to the gap between the two ops.
- **The craft station bag itself** (backpack page) is per-player and is never locked.
