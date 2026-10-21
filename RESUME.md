# Where to pick up (2026-10-21)

Branch `state-sync` (committed, not pushed; see `git log`). All agent branches are merged and
their worktrees removed. Build clean, all offline tests pass (`tests\build_tests.bat`,
`tests\build_state_sync_test.bat`, `tests\build_net_test.bat`, bots build). Release zip: `Documents\rf4mp-2026-10-21-bc11b55-87e58efc.zip` (installed 2026-10-21; same code as 7770022, installed earlier with "Start guest 2/3 (same PC).bat"; 7770022 = 597cd4f + guest slots 2..4 for more guest games on one PC; before 597cd4f the game ran
`ec95f8c`, the brainstorm round: scene fights, romance host-only, shops/requests, festivals, puzzles/barn).
597cd4f adds the leftovers round and session/network (5 agents, merged): shared-purse debt instead of a
lost overspend, Shop Box sales under the box lock; travellers follow the host's roll, no festival-eve invite
for a guest, per-player milestone talks, birthday talks host-only; Water Ruins crystal pair, Rune Prana leave
scenes wait for the room to empty, fishing catches after another's results, per-PC flags 1041/1044/1676;
join codes (STUN + hole punching), optional relay (`relay/` in the zip), F9 connection panel; rejoin from
the title (Shift+F10), `M_PEERLEFT` 50, duplicate links dropped before "full", multi-guest offline session
test; dedicated server assessed (§19, not built). Nothing of it is verified in game; test steps per item are
in DESIGN.md §18 open items 23..27.

Install: copy `rf4mp.exe` + `rf4mpdriver.dll` from the zip into `Documents\rf4s\` with RF4S closed
(`python tools/make_release.py --no-install` builds a new zip; never auto-install).

## Still open
- Explained to the user, not done: fast travel with the other player in the room (untested); storm days (on
  hold); the ending/credits with two players (not investigated).
- Dedicated server (§19): blocked on nights without the host's bed, saving outside the save menu, and the
  server's own player; leads listed there.
- Small known limits: search actors used up a second time by the other player; the purse debt is not saved
  (reloading forgives it); a guest whose first join failed at boot needs a restart to join; join codes are
  IPv4 only and symmetric NATs need the relay; the relay's Linux build is untested.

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
