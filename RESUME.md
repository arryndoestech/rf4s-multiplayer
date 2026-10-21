# Where to pick up (2026-10-21)

Branch `state-sync` at `37e16b2` (committed, not pushed). All agent branches are merged and their
worktrees removed. Build clean, all offline tests pass (`tests\build_tests.bat`,
`tests\build_state_sync_test.bat`). Release zip: `Documents\rf4mp-2026-10-21-37e16b2-648781bb.zip`
(NOT installed; the game folder runs `9e6eb3d`). Nothing of today's work is verified in game.

Install: copy `rf4mp.exe` + `rf4mpdriver.dll` from the zip into `Documents\rf4s\` with RF4S closed
(`python tools/make_release.py --no-install` builds a new zip; never auto-install).

## Left over from the code review (resume these)
- ui: `tests/bot_host.c` sends options 0x20D (friendly fire on, shared materials off; its comment says
  the opposite; the real host default is 0xB0B; DESIGN §17 also says 0x20D).
- ui: bots don't use M_NAME/M_VITALS/M_CHAT/M_EMOTE yet (`bot_guest` chat/emote commands, logging).
- ui: no test for the per-byte own bits (`ign_mask` / `ign_pat`) in `state_sync_test.c`; no
  sharedfiles test for two guests with different lists.
- ui: DESIGN §15 note for the panel/chat keyboard fixes, §17 for chat_test / proto_test.
- players: `emotes.c` `emotes_tick` fires Ctrl+1..9 while the chat box is open (skip while
  `overlay_chat_open()`).
- monsters: `apply_player_hit` measures range/knockback from the player puppet for a companion hit;
  `promote_restore` overwrites scene-spawned copies' task flags; a bound scene copy stalls a later
  scene of its own that waits on the actor; MK_EFFECT kind not range-checked.
- monsters/docs: DESIGN §10 5b may still say remote companions are untargetable until
  `companions_actor` exists (it exists).
- core: host relays some messages from unsynced guests; at most 8 kept guest characters; a guest
  that re-syncs loses its box locks; a second connection from an already-connected guest is accepted.
- world: a guest's M_LOADED keeps its ground-item entries on the host (documented).
- docs: §20 lacks ~50 minor RVAs; a stray "§9/§13" cross-reference in §13.

## Held back on purpose
- Session/network: NAT punch-through or relay, 3+ player test, dedicated server (§19), rejoining
  from the title, chat hotkeys while typing (see above).
- Archipelago: apworld-side launcher integration and guest "patch-only" mode (`git\RF4AP\rune4`);
  a guest's own extra AP files stay active.

## Not done because it needs in-game checks first
Event actors and festival crowds (scene work), barn monsters only one PC has out, companions'
species post-ticks, the ridden mount's effects, op 42 on companion puppets.

## Workflow notes
Parallel agents: one worktree + branch each (`git worktree add ../mp-wt-NAME -b agent/NAME state-sync`),
strict file ownership, the coordinator merges; rules file template in the session scratchpad
(`agent_rules.txt` / `review_rules.txt`). DESIGN.md is CRLF: edit via Python script files only.
No Co-Authored-By trailer; never push.
