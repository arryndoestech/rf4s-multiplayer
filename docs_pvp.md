# PvP: friendly fire between players (`src/pvp.c`)

> **Purpose.** Optional friendly fire: with the host's toggle on, a player's melee attacks and spells
> hit the other players' puppets on the attacker's PC, and the victim takes the hit on the victim's
> own PC through the game's own `Combat_ResolveHit` (defence, element, crit, status procs, flinch,
> knockback, i-frames, KO). Off by default; when off nothing changes.
> **Verified** 2026-10-20 by reading the RF4S.exe IDB (decompiler, disassembly, read-only) and a
> byte scan of RF4S.exe's `.text` for writes to hit-volume `+0x8A/+0x8B` (every hit confirmed as an
> instruction head in the IDB). Every address is `RF4S.exe+RVA`. Nothing has run in the game yet.
> **Status.** `pvp.c` compiles (`cl /W4`, no warnings). One code patch (17 bytes), checked against
> the expected bytes; six called functions are checked by their first 10 bytes.

## 1. The hit system (research)

### 1.1 Volumes and channels

A hit volume is a 448-byte record (`0x1C0`). Actors own three: `actor+0xE8` body
(`Widget_AllocWorkBufferAndInitMinimal` +0xA1940), `actor+0xF0` AttackInfo
(`AttackInfo_AllocOrInitForActor` +0xA1E80), `actor+0xF8` (unused by players).

| Offset | Field |
|---|---|
| +0x00 u16 | shape (low 11 bits: 1 circle, 2 box, 3 sphere, 4 quad), top 5 bits = ring write index |
| +0x04 u32 | serial (`g_hitTaskScratchState+64` counter; a new one per armed hit window) |
| +0x08 u32[32] | ring of serials already hit (dedup) |
| +0x88 / +0x89 u8 | attacker priority / target priority (pair needs `a+0x88 >= b+0x89`) |
| **+0x8A u8** | **channel bit** (the volume's own channel) |
| **+0x8B u8** | **test mask**: channels this volume tests as an attacker |
| +0x8C u32 | flags: 1 collidable, 2 inactive, 0x20 no ring on this side, 0x408 "connected", 0x40000000 done this frame |
| +0x90 | owner actor |
| +0x98 | handler when this volume is the attacker, called `(self, other)`: `Combat_ResolveHit` for every AttackInfo |
| +0xA0 | handler when this volume is the target, called `(attacker, self)` |
| +0xB0/+0xB2/+0xB4 i16 | position, whole units (body: `actor x>>12 + [+0x150]`, written by the post-tick) |
| +0xB6 | radius (circle) |
| +0x130..+0x162 | AttackInfo fields (§3) |

Per-frame flow: `Actor_PostTickEnvironmentalAndStatusDamage` (+0xA0530) writes the three volumes'
positions and calls `HitTask_RegisterChildTaskInChannels` (+0x243000) on each (skipped when the
actor's task is dying or `control_flags & 0x40000020`). Registration appends the pointer to the
256-entry pool at `g_hitTaskScratchState` (+0xE9E778) `+0`, bumps the channel count `+16+ch` and ORs
`+0x8B` into the channel's compatibility byte `+40+ch`. `HitTask_Tick` (+0x243260) sorts the pool
by `+0x8A` and builds per-channel offsets (`Renderer_SortDrawListsAndBuildPrefixSum` +0x243110, a
misnomer), then `HitTask_Tick_IterateAllChannelPairs` (+0x243380) runs every (a, b) channel pair
whose compat byte allows it, `HitTask_IteratePairsAndDispatchCollisionWithDedup` (+0x243440) filters
each pair (attacker `+0x8B` has bit b, both collidable, neither done/inactive, priority, ring dedup),
`Collision_DispatchByShapePairAB` (+0x243680) tests the shapes, and
`Hit_InvokePairHandlersAndRecordRecentHitId` (+0x244010) calls `a[+0x98](a, b)` then
`b[+0xA0](a, b)`. When both return 0 the serials go into the rings (one hit per armed window) and the
attacker gets `0x408` (the "connected" bit the timeline ops test). At the end of `HitTask_Tick` the
pool is copied to the "previous frame" pool (`+8`, read by targeting code) and cleared.

**Channel assignments** (all immediate writes of `+0x8A/+0x8B` in the exe):

| Volume | `+0x8A` channel | `+0x8B` tests | Set by |
|---|---|---|---|
| default body | 4 = ch2 | 5 = ch0, ch2 | `Widget_AllocWorkBufferAndInitMinimal` (`66 C7 .. 04 05` at +0xA19F6) |
| default AttackInfo (monster weapon) | 8 = ch3 | 1 = ch0 | `AttackInfo_AllocOrInitForActor` (+0xA1F15, `0x108`) |
| **player body** | 1 = ch0 | 5 = ch0, ch2 | `Player_CreatePlayerActorTask` +0x164BC0 / +0x164BCE |
| **player weapon** | 2 = ch1 | **4 = ch2** | `Player_CreatePlayerActorTask` +0x164BE1 / +0x164BEF |
| player interact volumes (inner +672/+976/+1296) | 2 = ch1 | 5 / 5 / 4 | `Player_CreatePlayerActorTask` (`0x502`, `0x502`, `0x402`) |
| **companion in party** body / weapon | ch0 / ch1 | 5 / **4** | `Companion_FinalizeInPartyAllocStatsAndGauge` +0x15AFD8.. |
| tame leaving party | ch2 / ch3 | 5 / 1 | `Actor_ResetToTameAndLeaveParty` +0x15B1BF.. |
| spells / effect tasks | **copied from the caster's AttackInfo** | copied | `EffectTask_BindDescriptorAndApply` +0xED53B/+0xED556, several `MagicEffect_Slot*` |
| a few fixed spell volumes | ch3/ch4/ch1 | 5 or 2 | `MagicEffect_Slot83/90/166/192` |
| warp points | ch4 | 5 | `MapObj_InitWarpPoint*` (`0x510`) |
| fishing lure / fish | ch5 | ch5 | `Fishing_Spawn*` |
| map entities | ch6 | ch0 | `MapEntity_RecomputeTileLink` (`0x140`) |
| thrown items | copied, test 5 | | `Item_ApplyThrowVelocity` |

So "who can hit whom" is purely channels: player and companion weapons test ch2 (monster bodies);
monster weapons test ch0 (player and companion bodies). **Channel 7 (`0x80`) is never set anywhere**
(no immediate write, and the register-copy sites copy from volumes that never have it).

### 1.2 What a hit does: `Combat_ResolveHit` (+0xA2A50)

`(attack_volume, target_volume)`; defender = `target+0x90`, attacker = `attack+0x90` (a projectile
for spells). Returns 0 = handled, 1 = rejected. In order:

1. Reject: task pool paused (`attacker task+0x18 → +112/+116`), either task dying, self-hit (unless
   `attack+0x8C & 2`), `control_flags & 0x20` on either, attacker or defender height `+0x50 < -180224`.
2. `Combat_IsImmuneToHit` (+0xA40F0): only for thrown items (attacker flag 0x10).
3. Defender `stats+172 & 0x20` (invulnerable) with `base >= 0` → reject; `& 0x8` (guard) → hit-stop
   only. `+164` non-zero → reject. Incapacitated (knocked down) → reject.
4. **Friendly filter:** NPC-side defenders (`flags & 2`, char < 48; tamed `+486 >= 0`; chars
   273..275, 301..303) reject attackers whose owner-resolved flags have `0x10201` (player side).
   A player defender (`flags 9`, `+486 = -1`) is never in this branch.
5. Crit roll from the attack's actor `stats+72` vs defender `stats+76` (projectiles: no stats, no crit).
6. Hit-stop 5/5 on both (8 for monster defenders), hit spark/flash (`Action_TriggerAttacker` kinds
   2/3, or 4/5/3 on a crit), `Combat_PlayHitSfxByElementAndWeaponCategory` (+0xA2680).
7. `Combat_ApplyDamageAndEffects` (+0xA2040) → `Combat_ComputeDamage` (+0x95A70, the whole formula,
   see docs/36 §3) → `Actor_DecrementHP` (+0xB1C60) → `DamageNumber_Spawn` (+0xB57F0) → HP drain
   heals the attacker → `Combat_GetStatusProcMask` (+0x961B0) status procs.
8. Player defender with damage > 0: `Combat_ApplyAttackEntry(defender, 88 + crit)`.
9. Knockback: angle `atan2(defender − attacker)`, defender velocity `+148 = attack+308 × (4096 −
   stats+64)`, attacker recoil, launch `+120`, stagger `+576 = attack+332 × stats+68`.
10. `Actor_OnHitReceived` (+0xA6DF0) → `Actor_EnterHitStaggerState` (+0xA6F90) /
    `Actor_OnHitDispatchKnockbackOrDefeat` (the flinch, knockback, KO).
11. Also writes `attacker+280 = defender` and `defender+288 = attacker` ("last attacker").

`Combat_ApplyDamage_RpThenHp` (+0xB1DB0) is only the `attack flags & 0x100` path (direct RP/HP
cost, no reaction).

## 2. Design

### 2.1 Attacker PC: detect "my attack hit a puppet"

- **Hurt volume = the puppet's own body volume** (`puppet+0xE8`). The puppet's post-tick never
  registers it (docs_puppet.md §4). `pvp_tick` sets `+0x8A = 0x80` (ch7), `+0x8B = 0` (never an
  attacker), clears the two handlers, writes the position like the real post-tick, and registers it
  once per frame (not if it is still in the pool from a frame in which `HitTask_Tick` did not run).
  Skipped while the puppet is hidden (scene here, sender hidden), dying, or the field is not ready.
- **Only slot 0 tests ch7:** every tick `g_playerActor[0]->attack_info(+0xF0)+0x8B |= 0x80`.
  Spells copy the caster's `+0x8A/+0x8B` at spawn, so slot 0's spells test ch7 too. Companions
  (their own AttackInfo, `+0x8B = 4`), companion spells (copied from the companion), monsters
  (ch3 → ch0), NPCs and thrown items (test 5) never see the puppet. Monsters do not target it either:
  monster targeting scans `g_playerActor[]`, and `Combat_FindNearestEnemyTo` (+0x138720) uses the
  caster's own test mask over the previous-frame pool.
- **The hit itself:** the attacker handler call in `Hit_InvokePairHandlersAndRecordRecentHitId` is
  patched (§4) to call `pvp_pair_cb(a, b)`. When `b` is in ch7 (only puppet bodies are) it records a
  `PvpHit` from the AttackInfo `a` and returns 0, so the game records the hit in the rings (one hit
  per armed window, multi-hit moves re-arm with a new serial) and sets the attacker's connected bit
  (combo chains behave as on a monster). `Combat_ResolveHit` never runs against a puppet. Every
  other pair calls `a[+0x98](a, b)` exactly as before.
- Local feedback only: hit-stop 5/5 on the attacking actor, spark (action 2) + flash (action 3) at
  the anchor midpoint, `SE_ATTACK_01` (0x1002279). The puppet takes no damage and does not flinch;
  the victim's flinch shows up on the puppet through the normal state sync.
- The owner check: the attack's owner, resolved through the projectile parent chain as
  `Combat_ResolveHit` does (`owner+0x10 & 0x100` → `task+0x58` parent → `+0xB0` work buffer, twice),
  must be `g_playerActor[0]`.

### 2.2 Victim PC: apply the hit with the game's own code

`pvp_apply_incoming` queues; `pvp_tick` applies when the field is ready, no scene, my task pool is
not paused (menus), the room matches and the attacker's puppet exists (waits up to 90 ticks, then
drops with a `PVPR_DROPPED` result). Then:

1. Build an AttackInfo in a static 448-byte buffer: `+0x8C = 0x201`, owner `+0x90` = **the attacker's
   puppet on this PC**, `+0x98 = Combat_ResolveHit`, anchor `+0xB0/+0xB2`, and all of `+304..+354`
   from the message.
2. Dress the puppet as the attacker for the call: `flags (+0x10) = 8` (human, not "player": no
   XP awards, no attacker-side status entries, not a projectile or item), `control_flags &=
   ~0x40000020`, `misc_combat_flags` bit 0x10000 from the message, height 0, `stats+72` = the sent
   crit chance, `stats+408` (accessory) → a stand-in `EquipItemStats_t` whose `special_bits` (+8)
   are the attacker's accessory bits (so pierce `0x4000000` and the other owner-side
   `Player_CheckStatusFlag` tests use the attacker's gear, not the victim's copy).
3. `Combat_ResolveHit(fake, g_playerActor[0]+0xE8)`.
4. Restore the puppet's whole `Actor_t` (600 B) and stats block (608 B) from snapshots, and slot 0's
   `+288` (last attacker), so nothing keeps a pointer to a puppet.
5. Queue a `PvpResult` (HP lost, KO bit) for the attacker; `pvp_show_result` there spawns a damage
   number over the victim's puppet.

Knockback goes away from where the attacker's puppet stands on the victim's PC (what the victim
sees). The message's attacker position is only used to drop hits more than 400 units away.

## 3. Damage model (chosen)

**Raw attack on the attacker's PC, defence on the victim's PC, both by the game's own code.**
`AttackInfo+324` (base attack) is already the attacker-side half: melee =
`Actor_ComputeBuffedAtkOrDef` (ATK or MAT, weapon, weapon skill, buffs) filled by
`Attack_PopulateAttackInfoFromWeaponAndStatus` (+0xAB7A0) when op 10 arms the window; spells =
`Combat_FillAttackInfoFromEffectKind` (+0xED2D0: record scalars × ATK/MAT, charge level, element
skill bonus). Also sent: `+328` motion value / charge multiplier, `+320` flags (element bits,
magic, ignore-defence, no-variance, ...), knockback `+304..+316`, `+332`, hunger `+334`, procs
`+340..+352`, HP drain `+354`, the attacker's crit chance and accessory bits.

The victim's `Combat_ComputeDamage` then applies the victim's DEF/MDF, armour break, crit (defence
halved for a player defender), the victim's level knob and difficulty, element affinity and
magic-skill resists, floor, multiplier, variance. Status procs roll against the victim's resists;
knockback against the victim's resist and weight.

Known differences from a "real" hit:

- Spells are replayed with a non-projectile owner. Fire: the ×4352/4096 base boost that only
  melee gets is pre-divided out on the attacker side (exact up to rounding). **Light spells** get
  the melee-only "defence ×0.875" (not compensated).
- HP drain heals the puppet (then restored), not the real attacker.
- No weapon XP / no element-skill XP on hit for the attacker; the cast-time XP and RP cost still
  happen normally.
- The "lucky" accessory 1-in-4 forced 4096 damage (`Player_CheckStatusFlag(defender, 0x8000)`) is
  the defender's, as in the game.
- Heal attacks (negative base) that hit a puppet heal the victim (only with PvP on).

## 4. Patches and hooks

| Site | RVA | Expected bytes | Replacement | Why |
|---|---|---|---|---|
| attacker handler call in `Hit_InvokePairHandlersAndRecordRecentHitId` | **+0x2440BC** (17 B) | `48 8B 83 98 00 00 00` `48 85 C0` `74 0D` `48 8B CB` `FF D0` (mov rax,[rbx+98h]; test; jz +0x2440D5; mov rcx,rbx; call rax) | `48 8B CB` `48 8B D7` `E8 <rel32 → thunk>` `66 0F 1F 44 00 00` (mov rcx,rbx; mov rdx,rdi; call pvp_pair_cb; nop6) | route "attack vs puppet" away from `Combat_ResolveHit`. `rdi` = target volume (from `rdx` at +0x24403A, never changed). A NULL handler returns 0 = the same path as the old `jz` (esi stays 0). No jump lands inside the 17 bytes (only +0x2440B0/+0x2440B6 jump to +0x2440BC). The thunk is `FF 25 00000000 <dq pvp_pair_cb>` in `exec_alloc` memory. |

The patch stays installed when PvP is off; `pvp_pair_cb` then only forwards (and still shields any
leftover ch7 entry).

Called functions (first 10 bytes checked by `pvp_install`):

| Function | RVA | First 10 bytes |
|---|---|---|
| `Combat_ResolveHit` | +0xA2A50 | `48 89 5C 24 18 55 56 57 41 54` |
| `HitTask_RegisterChildTaskInChannels` | +0x243000 | `4C 8B 05 71 B7 C5 00 4C 8B D1` |
| `Action_TriggerAttacker` | +0xB55B0 | `48 89 6C 24 10 48 89 74 24 20` |
| `DamageNumber_Spawn` | +0xB57F0 | `85 D2 0F 84 1A 03 00 00 53 55` |
| `Player_CheckStatusFlag` | +0xB24C0 | `40 53 48 83 EC 20 8B DA 48 85` |
| `Sfx_PlayAtWorldPos` | +0xA4770 | `48 89 5C 24 10 48 89 6C 24 18` |

Data written at runtime (no code): `puppet+0xE8` volume `+0x8A/+0x8B/+0x8C/+0x90/+0x98/+0xA0/+0xB0..`;
`g_playerActor[0]+0xF0` `+0x8B` bit 0x80 (cleared when PvP goes off); the victim-side puppet fields
listed in §2.2 (restored); slot 0 `+288` (restored).

Globals: `g_playerActor` +0xE15078, `g_currentMapTask` +0xE15188, `g_currentScene` +0xE98FA8,
`g_globalGameStateFlags` +0xE94F6C, `g_currentRoomId` +0x9EC578, `g_hitTaskScratchState` +0xE9E778
(`+0` pool pointer, `+0x30` u16 count).

## 5. API (`src/pvp.h`)

```c
int  pvp_install(void);                 /* once at startup (after mp.c's g_base is set) */
void pvp_set_enabled(int on);           /* host option, distributed by mp.c; default off */
int  pvp_enabled(void);
void pvp_tick(void);                    /* every tick in mp.c's tick hook, AFTER puppet_tick() */
int  pvp_take_outgoing(PvpHit *out);    /* drain; send each to player out->victim (reliable) */
void pvp_apply_incoming(const PvpHit *h, int attacker_player);  /* on receipt, sender = attacker */
int  pvp_take_result(PvpResult *out);   /* drain; send each to player out->attacker (reliable) */
void pvp_show_result(int victim_player, const PvpResult *r);    /* on receipt, sender = victim */
```

`PvpHit` is 80 bytes packed (`PVP_VER` 1), `PvpResult` 12 bytes. Suggested proto.h additions:
`M_PVP_HIT` (`type, from, PvpHit`), `M_PVP_RESULT` (`type, from, PvpResult`), the toggle as a host
option bit (or `M_PVP_ON`), and a `PROTO` bump. Only the host's toggle counts: guests call
`pvp_set_enabled` with what the host sends. A guest-to-guest hit is routed through the host like
other messages (the victim index is a player index).

## 6. Needed from puppet.c

Both already exist in the working tree (`puppet.h` lines 66-67, `puppet.c` +741/+749):
`void *puppet_actor(int peer)` (live, non-dying body or NULL) and `int puppet_player_of(void *actor)`
(peer 1..3, **0** if not a puppet). pvp.c uses them as they are. No other puppet change: puppet.c
never registers the body volume, so the ch7 settings do not conflict.

## 7. Test first (uncertain parts)

1. **The patch site** (log "patched pvp pair handler call at +2440BC"). With PvP off, fight a
   monster: damage, combos, companions, being hit must all be unchanged (every hit pair now goes
   through `pvp_pair_cb`).
2. **Registration timing:** the puppet volume is registered from the tick hook, before
   `Task_RunTickChain`. It must be in the pool when `HitTask_Tick` runs (log line "pvp: hit puppet"
   on a swing). If no hit is ever logged, check `g_hitTaskScratchState+0x30` count before/after.
3. **Melee:** each swing of a combo gives one hit line (new serial per swing); a multi-hit move
   one line per window. The combo chain should continue as after a monster hit.
4. **Spells:** Fireball (projectile), Water Laser, Earth Spike, a charged staff cast. Spells that
   hard-code their masks (`MagicEffect_Slot83/90/166/192`) will not hit puppets (by design).
5. **Victim side:** HP loss, hurt clip, knockback direction away from the attacker's puppet, status
   procs with a poison weapon, i-frames during a knockdown (rejected hits log "rejected by
   Combat_ResolveHit"), KO at 0 HP (the normal faint path), and that the puppet does not stay in a
   weird state afterwards (its whole actor is restored).
6. **Companions and monsters:** with PvP on, a companion swinging through the puppet and a monster
   attacking near it must produce no hit lines and no damage. Homing spells of slot 0 may now curve
   toward a puppet (`Combat_FindNearestEnemyTo` sees ch7 through slot 0's mask); expected.

## 8. Test recipe with one game instance (mode=local)

`mode=local` echoes my own state back as puppet 1, 32 units to the right (30 ticks behind).
Wire mp.c's local loop as:

```c
pvp_set_enabled(1);                       /* or an ini/options toggle */
puppet_local_echo(30, 32 << 12);
puppet_tick();
pvp_tick();
while (pvp_take_outgoing(&h)) pvp_apply_incoming(&h, h.victim);  /* the echo puppet "is" the attacker */
while (pvp_take_result(&r))   pvp_show_result(1, &r);
```

1. Load a save with a weapon, stand next to the echo, swing at it. Expect per swing: spark + flash +
   sound on the echo, "pvp: hit puppet of player 1", then next tick "pvp: hit from player 1:
   applied, HP a -> b", my own hurt reaction with knockback to the **left** (away from the echo), a
   damage number on me (game) and one on the echo (`pvp_show_result`).
2. Repeat with a spell (Fireball), a charged attack, and a weapon with an element.
3. Toggle off: swings pass through the echo, no log lines.
4. Walk a companion and a monster into the echo with PvP on: nothing.
5. Two-PC test after that: both directions, a guest hitting the host, and a hit during the victim's
   menu (queued up to 90 ticks, then dropped).

## 9. Not handled

- The attacker sees no flinch on the puppet until the victim's state arrives (one round trip).
- No PvP rules beyond the game's (no team setting, no KO protection, no friendly-fire scaling);
  a scale factor could be applied to `base_atk` in `on_puppet_hit`.
- Thrown items and tools (hoe, axe...) never hit puppets (thrown items test 5; farm tools use the
  interact volumes, not ch7).
