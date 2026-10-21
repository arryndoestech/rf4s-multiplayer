# Where to pick up (2026-10-21)

Branch `state-sync` at the commit after `f355476` (committed, not pushed). All agent branches are merged and
their worktrees removed. Build clean, all offline tests pass (`tests\build_tests.bat`,
`tests\build_state_sync_test.bat`, `tests\build_net_test.bat`, bots build). Release zip:
`Documents\rf4mp-2026-10-21-f355476-7ff9dccc.zip` (NOT installed; the game folder runs `4c1eb52`).
It adds the clock-speed fix and every code-review leftover. Nothing of it is verified in game.

Install: copy `rf4mp.exe` + `rf4mpdriver.dll` from the zip into `Documents\rf4s\` with RF4S closed
(`python tools/make_release.py --no-install` builds a new zip; never auto-install).

## Still open
- An open box during a guest resync: edits made between the resync request and the snapshot are
  overwritten by the snapshot. Fix idea: freeze or close the box screen while a resync runs (`locks.c`).
- `tests/bot_guest.c`: the guest id is fixed (`0xB07B07B07`), so two bot guests on one host now replace
  each other (duplicate-connection drop). Make it configurable or random.
- `tests/`: no `net_test` case for `netc_drop` yet.
- docs: DESIGN §9 (~line 1015) and the events section (~1115) still say M_LOADED always frees boxes
  and tokens; a resync (`ML_RESYNC`) no longer does. §20 lacks ~50 minor RVAs.

## In-game checks for the new release
- Two-player clock: about one game minute per real minute; the hour rolls promptly.
- Resync with a box open keeps the box locked to that guest.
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
