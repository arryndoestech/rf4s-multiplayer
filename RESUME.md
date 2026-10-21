# Where to pick up (2026-10-21)

Branch `state-sync` (committed, not pushed; see `git log`). All agent branches are merged and
their worktrees removed. Build clean, all offline tests pass (`tests\build_tests.bat`,
`tests\build_state_sync_test.bat`, `tests\build_net_test.bat`, bots build). Release zip: `Documents\rf4mp-2026-10-21-ec95f8c-11e4c47b.zip` (NOT installed; the game folder runs
`f355476`). Since f355476 it adds: the open box kept through a resync; the brainstorm round (5 agents,
merged): story / town-event / request scene fights shared from the scene's PC and no room handoff mid-scene
(the Yokmir orc bug, `MON_VER` 9, `MK_WANT`), seal doors wait for the authority; romance, marriage and
children host-only for guests (`relations.c`, §10c), friendship as one host-wins unit; shared shop random
pages and daily visitor, kill requests counted once, Prince bits per bit, guest typhoon orders (`requests.c`,
`M_ORDER` 45); judged festival results per entrant, guest festival morning, per-player White Day presents;
floor switches shared live, per-PC flags 352..361, barn produce claimed once, barn positions on every map
(`M_WOBJ` 47). Nothing of it is verified in game; each agent's test steps are in DESIGN.md §18 open items.

Install: copy `rf4mp.exe` + `rf4mpdriver.dll` from the zip into `Documents\rf4s\` with RF4S closed
(`python tools/make_release.py --no-install` builds a new zip; never auto-install).

## Still open
- Brainstorm items left by the user: fast travel with the other player in the room (explained, untested);
  storm days (explained, on hold); the ending/credits with two players (explained, not investigated).
- Agent leftovers: Water Ruins B17 two-lever race; Rune Prana leave scenes reset another player's levers;
  festival-eve date invite to a guest plays lines; milestone/birthday talks go to the first talker; a guest's
  daily traveller roll can replace the host's (`guest_roster`); fishing entrant's catches after another
  player's results; gold overspent by both inside one sync window; Shop Box sold twice by villagers on two
  PCs; flags 1041/1044/1676 cleared on map entry still shared.
- `tests/bot_guest.c`: the guest id is fixed (`0xB07B07B07`), so two bot guests on one host now replace
  each other (duplicate-connection drop). Make it configurable or random.
- `tests/`: no `net_test` case for `netc_drop` yet.

## In-game checks for the new release
- Two-player clock: about one game minute per real minute; the hour rolls promptly.
- Resync with a box open keeps the box locked to that guest, and its edits during the resync stay
  (0a30f17: locks.c pause_tick; RF4MP_LOCKTEST or a forced ss_need_full).
- A guest at the title: nobody sees its puppet, monsters or chests.
- Restart the guest's game and rejoin: the old player leaves at once (not after 30 s).
- Drop an item, go straight to the title and reload: no duplicate.
- Players joining on the same spot step apart (host stays, guests 8 units right/left).

## Held back on purpose
- Session/network: NAT punch-through or relay, 3+ player test, dedicated server (§19), rejoining
  from the title.
- Archipelago: apworld-side launcher integration and guest "patch-only" mode (`git\RF4AP\rune4`);
  a guest's own extra AP files stay active.

## Not done because it needs in-game checks first
Event actors and festival crowds (scene work), barn monsters only one PC has out, companions'
species post-ticks, the ridden mount's effects, op 42 on companion puppets.

## Workflow notes
Parallel agents: one worktree + branch each (`git worktree add ../mp-wt-NAME -b agent/NAME state-sync`),
strict file ownership, the coordinator merges; rules file template in the session scratchpad
(`agent_rules.txt` / `review_rules.txt`). DESIGN.md is CRLF: edit via Python script files only.
No Co-Authored-By trailer; never push. Keep `Documents\rf4mp-2026-10-20-448614a.zip` (make_release
deletes old zips: copy it aside first and back with `cp -n`).
