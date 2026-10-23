# Where to pick up (2026-10-21)

Branch `state-sync` (committed, not pushed; see `git log`). All agent branches are merged and
their worktrees removed. Build clean, all offline tests pass (`tests\build_tests.bat`,
`tests\build_state_sync_test.bat`, `tests\build_net_test.bat`, bots build). Release zip: `Documents\rf4mp-2026-10-23-eec337c-32f01266.zip` (installed 2026-10-23). eec337c = 5c238d0 +
SECURITY: encryption + host identity (netcrypt, Monocypher 4.0.2, transport protocol 2, session PROTO 21, 36-char
join codes with an 80-bit host key fingerprint, known_hosts TOFU), join approval + session password (joinauth,
rejoin tickets), AP allowlist + consent prompt (src/ap_allowlist.h from tests/data/make_ap_allowlist.py; launcher
opt-out ap_trust_host), hardening of net/session/files (secnet), gameplay handlers (secgame, netguard.h), host relay
budget + snapshot rate (secrelay), fuzz harnesses (tests/build_fuzz.bat), fontpick overflow fix. DESIGN §21. Open:
crash dumps may capture key pages; script VM not reviewed for native-code ops. 5c238d0 = e2d754b +
the AP-only regions (ap_item_bits, clock_rate) synced only while an AP session is active. e2d754b = 1b2705e +
AP item-state bytes shared (ap_item_bits), AP audit (item patches applied on guests from synced bits, inferred
fixups for caves, clock_rate region for /ts), emote pictures in the wheel and F9 (emoteicons). AP decisions open:
crafting level ups for everyone, traps host-only, DeathLink for any player, spell items to shared storage - all need
the AP client to report grants in ap_session.json. 1b2705e = b24b4ab +
CJK chat (IME, the game's Noto Sans font, paste; cjkchat), items thrown through a map exit (mapjthrow), monster
level scaling option (lvlscale, MonState.lvl_added). Open items 55..57. b24b4ab = 9c20c44 +
others stay visible while waiting in bed (bedwait), shared map reveal option + live minimap redraw (mapreveal),
Disable Escape Off/Boss battles/Always (noescape), bosses switch targets option (bossaggro), dizzy chicks over other
players and companions (stunfx). Open items 50..54 in DESIGN §18. Open offers: dizzy chicks over monster mirrors; status icons over other players' heads. 9c20c44 = 59f6851 +
solo launcher shows the [fixes] check boxes, F9 Session split into Session / Connection / Options tabs.
59f6851 = ebdbbd6 +
AP guards for the client's first ap_session.json build, player list room under the name, monster/boss HP scaling
(hpscale, off by default), reward boxes for everyone (rewardchest), controller for F9 + emote wheel (pad), session
stats (M_STATS 65, popup off by default), clock-in-menus test (no change), recipe-book test (already shared), link
statistics + save reminder in F9 (netsave). Open items 43..49 in DESIGN §18. ebdbbd6 = fcad5c4 +
thrown crates hit players with friendly fire (cratehit), weapon-hit crates hop and break everywhere (cratebreak),
rf4mp.exe --suspended / --install-direct-start (Archipelago), ap_session.json sync to guests (apsession, M_APSESSION 37),
session summaries + clock lines in the logs + tools/sessionlog.py (sessrep). Test checklist page:
https://claude.ai/artifact/GCquexA8voExyUWCa2PK4U ; AP maintainer page: https://claude.ai/artifact/TCthFGCuatRQFGXGbTMGPg.
fcad5c4 = b1c714e +
no rf4mp.ini in the zip (rf4mp.exe writes src/rf4mp_default.ini when missing). b1c714e = 78a6497 +
every log in rf4mp\logs (the current one too; leftovers next to RF4S.exe move in). 78a6497 = 6c12cf1 +
an app icon (src/rf4mp.ico, two turnips; rf4mp.exe + launcher window). 6c12cf1 = c295124 +
redesigned launcher (launcher2), Character Lest/Frey only, automatic guest numbers on one PC (claim_guest_slot),
"Allow a different mod version" under Advanced. c295124 (installed before it): c295124 = 0f94a55 + third
players see the heal bursts + hook thunk pool 4 KB -> 64 KB (a guest ran out: portrait layout and two bed hooks
were off). 0f94a55 (installed before it):
0f94a55 = 6e0aa27 + launcher window (launcherui), healing/curing other players (partyheal, M_PVP_HEAL 63),
joining from the title after a failed boot join + links surviving short drops (latejoin; [mp] join_retry,
link_timeout).
6e0aa27 = 0b90bc4 + a guest can play the other main character (F9 Character, [mp] gender=lest|frey; agent/gender).
0b90bc4 = 4f703e4 + robustness round: desync checks with targeted repairs (desync.c, M_SYNCCHK,
[mp] desync_every), fault reports with warnings / F9 list / restarts (fault.h), crash reports in rf4mp\crashes
and the Ctrl+F12 / F9 bug report zip (crashdump.c, bugreport.c). 4f703e4 = 2dcd573 + chat with T when alone.
2dcd573 (installed before it):
2dcd573 = 4e60181 + no costume icon / remote markers on the title screen, the bed waits for everyone again
(stale PF_IN_BED; one night = one day; daybugs), the carried-furniture walk no longer faults and switches ground
items off (the Lumber Box; lumberbox). Open: Volkanon named Handicraft on Bean Toss day (REG_FESTA 17), cause
not found (DESIGN §13). 4e60181 was:  f7f4e16 + "show the other players" always on (option hidden), barrier rooms kept when the
authority faints + Water Ruins trap chest shared (barrierkeep), status tags in the player list (statuslist),
other players' spells replayed (spellvis), furniture break guarded + flagless crates / theatre furniture
shared (liftbox). f7f4e16 adds: overlays movable with the mouse while F9 is open (rf4mp.ini [ui] *_pos), chat while waiting in
bed / the festival lobby, and the swapped portrait laid out with the costume's speaker slot (no stray face square).
e2e9f38 (installed as 848ed79) added the whole cutscene-safety round and the bug reports after bc11b55: Volkanon/Clorica
(story-locked villagers, kept story prompts), scene cast (scenes own their villagers, claims, talk refusal,
unlock re-plan, emote balloons, nav path guard), scene gating (one-shot triggers kept, item scenes parked, town
events owned by their starter, pay-once, story sleeps wait for everyone, request turn-in gate), scene results
(multi-bit flag fields merged whole, story max, guest deltas kept through nights/fulls), event actors for all
(MK_EACTORS, MON_VER 11), boss forms (Ambrosia, Magnuto) + menu/cutscene handoff, throws/furniture/lifted
actors visible, portraits, separate throw option, F9 Resync/Reconnect, bed notices, kept logs (rf4mp\logs),
blocked box deposits, request reward crash guard, no ground-item spawns during menus. Nothing of it is
verified in game; per-item test steps are DESIGN.md §18 open items 28..31 and the agents' sections.
Research reports for the cutscene work: the session scratchpad cutscene_research/ (not in the repo).

Install: copy `rf4mp.exe` + `rf4mpdriver.dll` from the zip into `Documents\rf4s\` with RF4S closed
(`python tools/make_release.py --no-install` builds a new zip; never auto-install).

## Still open
- Explained to the user, not done: fast travel with the other player in the room (untested); storm days (on
  hold); the ending/credits with two players (not investigated).
- Dedicated server (§19): blocked on nights without the host's bed, saving outside the save menu, and the
  server's own player; leads listed there.
- Small known limits: search actors used up a second time by the other player; the purse debt is not saved
  (reloading forgives it); join codes are
  IPv4 only and symmetric NATs need the relay; the relay's Linux build is untested.

## In-game checks for the new release
- Two-player clock: about one game minute per real minute; the hour rolls promptly.
- Resync with a box open keeps the box locked to that guest, and its edits during the resync stay
  (0a30f17: locks.c pause_tick; RF4MP_LOCKTEST or a forced ss_need_full).
- A guest at the title: nobody sees its puppet, monsters or chests.
- Restart the guest's game and rejoin: the old player leaves at once (not after 30 s).
- Drop an item, go straight to the title and reload: no duplicate.
- Players joining on the same spot step apart (host stays, guests 8 units right/left).

## Feature ideas kept in mind (user 2026-10-23: not now)
- Revive a fainted player instead of fainting home: as an option, held off.
- Warp to another player: as an item that drops randomly from monsters (not an F9 button). Do not build yet.
- Map pings everyone sees (come here / chest / boss). Not yet.
- Shared party requests (take one together, both rewarded). Not yet.
- Not wanted: an item trade window; translated mod texts. Not yet: guest marriage, a room/bed or field plot
  per player, two on one mount.
- Join through Steam (steam_api64.dll ships with the game): proposed, no answer yet.
- From the second list (user 2026-10-23, keep in mind, not now): ready check before a boss / festival; field ownership
  tint on tiles each player planted; co-op crafting (two players add materials at one station); villager gift tracker
  (who gave a gift today); party food buffs shared nearby (keep in mind only); show teammates' equipped rune abilities;
  PvP arena mode; co-op challenge runs with best times; player titles from the stats; gifting another player; festival
  scoreboards for every player; chat colours and quick-chat phrases; follow mode (auto-walk behind a player); a replay
  of the last minute in bug reports; a mod update check against the host's build.
- From the third list (user 2026-10-23, keep in mind): morning autosave of the host into a backup slot; keeping the
  last N host saves and guest records with a restore button; continue the last hosted slot from the launcher; option
  presets in F9; an away (AFK) status the clock and "all must sleep" ignore; voting on Prince Point orders; lending a
  villager companion to another player for the day ("pokemon?"). Asked about: monster level scaling per player count
  (#19) and team entries for festival contests (#25) - answered, no decision yet. Also keep in mind: rebindable mod
  keys (F9, chat, emotes, bug report); session recording of positions and events for offline replay, debug builds only.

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
