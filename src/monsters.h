/* monsters.c: shared field/dungeon monsters (v2). See DESIGN.md and DESIGN.md.
 *
 * Per map ONE PC simulates the monsters: the "map authority". Everyone else on that map mirrors the
 * authority's monsters:
 *
 *   Authority PC: the game's own encounter manager (gate_mng, g_activeKillAggregateList) spawns gates
 *     and their waves as usual. monsters.c tracks the gate actors (ids 10/11) and every kill-list
 *     monster that a gate spawned (ids 0..9, plus a generation byte and a stream epoch), streams their
 *     state and the gates' wave state, sends KILL/DESPAWN events, applies the other players' hits and
 *     tame attempts, lets monster AI pick puppets as targets and forwards monster attacks that land on
 *     a puppet to that player.
 *   Other PCs: the map-load spawn request is withheld (no gates, no waves), and each streamed monster
 *     becomes a MIRROR (an actor spawned by the game's own Actor_SpawnAtPos with its state tick
 *     replaced, positioned and animated from the stream, solid to the local player).
 *
 * Authority is sticky (v2): whoever streams a room keeps it. A player arriving on a room that someone
 * already streams becomes a mirror (no respawn). When the authority leaves the room, disconnects, goes
 * to the title, or is paused (menu/scene) for more than a second while another player is there, the
 * next player on the room (lowest index, not paused) ADOPTS the existing monsters: its mirrors become
 * real, AI-driven monsters in the same game slots with the streamed HP and position, and the gates are
 * rebuilt from their streamed Gen template with gate HP and wave counters, so the game's own
 * bookkeeping continues. A paused authority turns its own monsters into mirrors in place.
 *
 * v3: PLACES. A place = room id + place key (monsters_place_key). Outside the procedural dungeon the
 * key is 0 (a place is a room). On the maze floors (rooms 442..453, reused on every floor and cell)
 * the key names the dungeon run, the floor and the current cell, so two players only share monsters
 * when they stand in the same cell of the same floor of the same layout. The layout itself is made
 * identical on every PC: the floor generator is wrapped (seed from the host's synced daily seed and
 * the dungeon area, run inputs agreed through MsgPlace, the global RNG seeded for its guardian pick,
 * its uninitialised path array zeroed). Maze monsters are then shared like gate monsters: the cell's
 * contents spawn only on the authority (the spawn request is withheld elsewhere, which is what keeps
 * ProcDungeon_SpawnRoomContentsByCellType from running), and the authority's "cell populated" type
 * travels in MonPresence.
 *
 * v3: BOSSES (char 200..253, actor flag 0x800). Ids 12..15. The authority streams its bosses; on the
 * other PCs the boss their own event spawned is DEMOTED IN PLACE into a mirror of the authority's
 * boss (same char id), so each PC's event keeps its own actor, BGM and HP bar; in the maze (no event)
 * and in echo mode a fresh mirror is spawned. KILL makes each PC run the game's own boss defeat
 * (Boss_BeginDefeatSequence -> explosion -> Actor_OnDefeatedCleanup -> the defeat event of flag
 * 0x10000), so each PC's story flags are set by its own event. Kill-list monsters on a place with a
 * boss (effect summons) are shared like gate monsters; a mirror PC removes its own.
 *
 * Story/event monsters that are not bosses, and monsters on non-maze rooms that no gate spawned, are
 * never shared: each PC runs those itself. */
#pragma once
#include <stdint.h>

#define MON_VER        11      /* 3: MonMsgHdr.place, bosses (ids 12..15), maze floors, MonPresence.cell;
                                  4: MK_VIS, MonEvent.flags, MHF_GRAB, maze run numbers (MonMazeRun.run, MsgPlace.in_*);
                                  5: MonState.ailments (status conditions), MK_ITEM (thrown items' own effect);
                                  6: MK_NUMBER (damage numbers over shared monsters);
                                  7: MonHit.target / target_char (monster attacks on a remote companion),
                                     MonItem.flags (MIF_GIVEN: hand-fed items);
                                  8: MonHit.proj_char (bind / drain projectiles), the MHF_GRAB hold (MonHit.crit_q12 =
                                     the slam pulse range, MonHit.aux), MonResult.procs (status-skill XP), MK_ACTION
                                     (op 42 actions), more MK_EFFECT sources (boss scripted actions, 241's spikes);
                                  9: MK_WANT + MHOF_ASKED (the PC of a town-event / quest / story scene simulates
                                     its fight), MonPresence.busy (the authority's room-clear count for the doors);
                                  10: MonState.char_id = the form the authority shows (it changes for one id and
                                     generation when a boss changes form: bossform.h), a mirror changes form with it;
                                  11: MK_EACTORS (every event actor a scene spawned, shown on the other PCs of the
                                     place as a visual-only copy: monspawn.c, sceneactors.h) */
#define MON_IDS        16      /* 0..9 = kill-list monsters, 10..11 = gates, 12..15 = bosses */
#define MON_GATE_ID0   10
#define MON_BOSS_ID0   12
#define MON_PLAYERS    4       /* player indices 0..3 */

/* message kinds (MonMsgHdr.kind); every monster message travels as ONE proto type (M_MONSTER) */
enum { MK_STATES = 1, MK_EVENT, MK_HIT, MK_ATTACK, MK_RESULT,
       MK_PRESENCE, MK_GATES, MK_HANDOFF, MK_TAME, MK_TAME_RESULT,
       MK_VIS,                     /* v4: species visual state of tracked monsters (MonVis) */
       MK_EFFECT,                  /* a tracked monster cast an effect (MonEffect): projectiles on mirrors */
       MK_ITEM,                    /* v5: this player's thrown item hit a mirror (MonItem): used on the real monster */
       MK_NUMBER,                  /* v6: a damage number over a tracked monster on the authority (MonNumber) */
       MK_ACTION,                  /* v8: a tracked monster's attack timeline spawned an action (op 42): MonEffect,
                                      kind = the action id, level 0 */
       MK_WANT,                    /* v9 (to = the authority, hdr only, reliable): "my town-event / quest / story
                                      scene spawned a fight on this place: hand it to me" (monsters_want_place) */
       MK_EACTORS };               /* v11 (to everyone on the place, unreliable, from every PC with event actors):
                                      hdr + EaHdr + count x EaState (sceneactors.h), monspawn.c */

#pragma pack(push, 1)
/* MK_EFFECT: Effect_ApplyByKindAndSpawn(monster, kind, level) on the authority, replayed on the mirror */
typedef struct { uint8_t id, gen; uint16_t kind; int16_t level; uint16_t face9c, face9e; uint64_t rng; } MonEffect;
/* MK_NUMBER: DamageNumber_Spawn(monster, value, x, y, kind, a6, a7) on the authority; x/y from the actor */
typedef struct { uint8_t id, gen, kind, a6, a7, pad[3]; int32_t value, dx, dy; } MonNumber;
#pragma pack(pop)

/* MonState.flags */
#define MSF_GATE        0x01   /* a gate actor (id 10/11) */
#define MSF_HIDDEN      0x02   /* scene node hidden (invisible spawner, teleport blink) */
#define MSF_LOOP        0x04   /* model flags 0x4: the clip loops */
#define MSF_DYING       0x08   /* HP <= 0 on the authority (death knockback playing) */
#define MSF_UNTOUCHABLE 0x10   /* control_flags 0x20 (Combat_ResolveHit would reject hits) */
#define MSF_FRESH       0x20   /* spawned in the last 30 authority ticks: play the spawn puff */
#define MSF_BOSS        0x40   /* a boss (id 12..15, actor flag 0x800) */
#define MSF_EVENT       0x80   /* a non-boss monster a map scene spawned: a mirror PC binds its own copy */

/* MonHit.flags */
#define MHF_PROJECTILE  0x01   /* the attack volume belonged to a spell/projectile (owner flag 0x100) */
#define MHF_OWNER_BOOST 0x02   /* attacker misc_combat_flags 0x10000 */
#define MHF_COMPANION   0x04   /* the sender's companion landed it (credited to the sender's puppet) */
#define MHF_GRAB        0x08   /* v4, MK_ATTACK: the monster grabbed the victim's puppet on the authority
                                  (grab-slam-throw): v8: held, slammed and thrown on the victim's PC as the grab
                                  tick does it (grab_hold); before v8 / not knocked down: damage + knockdown */
#define MHA_THROW_NEG   0x01   /* v8, MonHit.aux with MHF_GRAB: the grabber's +0x88 is negative (the throw goes to -x) */

/* MonEvent.kind */
#define ME_KILL         1      /* died on the authority: run the defeat cleanup on the mirror */
#define ME_DESPAWN      2      /* left without dying (tamed, destroyed by the game): remove silently */

/* MonEvent.flags (v4) */
#define MEF_STORY       0x01   /* KILL of a boss whose defeat took the story path on the authority
                                  (Boss_BeginDefeatSequence queued an event instead of the explosion) */
#define MEF_CHAIN       0x02   /* KILL of a kill-list monster force-defeated by a boss defeat (240 / 248) */
#define MEF_FORCED      0x04   /* KILL forced by the RF4MP_TEST Ctrl+F4 key */

/* MonResult.flags */
#define MRF_APPLIED     0x01
#define MRF_KILLED      0x02
#define MRF_DROPPED     0x04   /* not applied: monster gone, wrong room, no attacker puppet, timeout */

/* MonPresence.flags */
#define MPF_PAUSED      0x01   /* this PC's world task pool is paused right now (menu, scene) */
#define MPF_AWAY        0x02   /* paused for > 60 ticks (debounced; clears after 120 unpaused ticks) */
#define MPF_AUTH        0x04   /* this PC simulates (streams) the monsters of the header's room */
#define MPF_SPAWNED     0x08   /* the authority's gates were placed on this visit (an adopter must not
                                  release its own spawn request) */
#define MPF_BOSS        0x10   /* v4: the authority streams a live boss on this place (late joiners skip
                                  the boss room's intro, events.c) */
#define MPF_BOSSDONE    0x20   /* the authority saw a boss defeated on this place on this visit: a player
                                  who comes in now finds the room cleared (its boss intro is refused) */

/* MonTame.kind */
#define MT_ITEM         1      /* give-in-hand (or thrown) food: MonsterTame_RollAttemptWithItem */
#define MT_PET          2      /* empty-hand brush/pet of a wild monster (stats +228 counter) */

#define MON_NOBODY      0xFF   /* MonMsgHdr.to = everyone / MonEvent.killer = unknown */

#pragma pack(push, 1)
typedef struct {
    uint8_t  type;       /* proto message type M_MONSTER (given to monsters_install) */
    uint8_t  kind;       /* MK_* */
    uint8_t  from;       /* sender's player index (0 = host) */
    uint8_t  to;         /* addressee's player index, MON_NOBODY = every player on the map */
    uint16_t room;       /* sender's g_currentRoomId; receivers drop other rooms (mp.c relays by it, offset 4) */
    uint8_t  count;      /* MK_STATES / MK_GATES: number of records */
    uint8_t  version;    /* MON_VER */
    uint32_t place;      /* v3: sender's monsters_place_key(); receivers drop other places */
} MonMsgHdr;             /* 12 bytes */

/* MK_STATES = hdr + u32 authority tick + u32 epoch + count x MonState (unreliable; reliable once at a
 * handoff). The epoch names one simulation lineage: a fresh authority picks a new one, an adopter
 * keeps the old one, so (epoch, id, gen) names one monster across authorities. */
typedef struct {
    uint8_t  id, gen;    /* id 0..11 (see MON_IDS), generation of that id on the authority */
    uint16_t char_id;    /* actor +0x08 (rf3NpcParam row); v10: the shown form (bossform.h bf_shown) */
    uint16_t level;      /* stats +440 */
    uint8_t  flags;      /* MSF_* */
    uint8_t  gate;       /* v2: 0 = none, 1/2 = member of gate id 10/11 (its behaviour work +144 list) */
    int32_t  x, y;       /* actor +0x58 / +0x5C, Q12 */
    int32_t  z;          /* actor +0x50 height_off_z, Q12 (negative = up) */
    uint16_t facing;     /* actor +0x9C */
    uint16_t model_yaw;  /* actor +0xA2 */
    uint16_t anim;       /* actor +0x1D0: current clip archive (absolute file index) */
    uint16_t anim_ord;   /* actor +0x1CC: clip ordinal (Player_StartAnimSequence argument) */
    float    anim_time;  /* model +392 */
    int16_t  rate_q8;    /* model +384, Q8 */
    uint16_t scale;      /* actor +0x88 scale_x, Q12 */
    int32_t  hp, hp_max; /* stats +0 / +8 */
    uint16_t status;     /* stats +172 status_flags, low 16 bits (informational) */
    uint8_t  ailments;   /* v5: actor +0xB4 & 0x7F, the status conditions: 0x01 poison, 0x02 seal, 0x04 paralysis,
                            0x08 sleep, 0x10 fatigue, 0x20 cold, 0x40 faint (the mirror shows 0x3F: the icon) */
    uint8_t  lvl_added;  /* lvlscale: levels the authority's level scaling added (lvlscale.h; 0 = none: older
                            builds sent 0 here, "reserved"). The mirror splits its raise by it (natural, then the added
                            part, recorded for a tame), a bound copy gets it on top of its own level */
} MonState;              /* 48 bytes */

typedef struct {         /* an AttackInfo, both directions: player -> monster (MK_HIT), monster -> player (MK_ATTACK) */
    uint8_t  id, gen;    /* the monster: the victim (MK_HIT) or the attacker (MK_ATTACK) */
    uint8_t  version;    /* MON_VER */
    uint8_t  flags;      /* MHF_* */
    uint16_t crit_q12;   /* attacker stats+72 (0 for projectiles); MK_ATTACK: unused (the mirror's own), v8 with
                            MHF_GRAB: the grabber's stats+16 + stats+28 (each slam pulse is rand(that) + 1) */
    int16_t  anchor_x, anchor_y;   /* attack volume +0xB0 / +0xB2 (whole units) */
    uint8_t  target;     /* v7, MK_ATTACK: the victim's actor: 0 = its player, 1 / 2 = its companion
                            g_playerActor[1] / [2] (the authority hit that companion's puppet); MK_HIT: 0, or
                            with MHF_COMPANION 1 / 2 = which of the sender's companions landed it (the
                            authority measures range and knockback from that companion's puppet) */
    uint8_t  aux;        /* v8, MK_ATTACK with MHF_GRAB: MHA_* */
    int32_t  att_x, att_y;         /* attacker world position Q12 (sanity check only) */
    uint32_t atk_flags;  /* AttackInfo +320 */
    int32_t  base_atk;   /* +324 */
    int32_t  mult_q12;   /* +328 */
    int32_t  kb_x;       /* +304 */
    int32_t  kb_speed;   /* +308 */
    int32_t  launch;     /* +312 */
    int32_t  launch_add; /* +316 */
    int16_t  kb_strength;/* +332 */
    uint16_t hunger;     /* +334 */
    uint16_t proc[7];    /* +340..+352 */
    uint16_t hp_drain;   /* +354 */
    uint32_t acc_bits;   /* attacker accessory bits (MK_HIT only) */
    uint32_t serial;     /* attack volume serial */
    uint16_t target_char;/* v7, MK_ATTACK with target 1 / 2: that companion's char id (actor +0x08) */
    uint16_t proj_char;  /* v8, MK_ATTACK: the attack volume's owner was a projectile of char 127 (bind), 270 or 271
                            (drain): the victim's PC starts the action Combat_ResolveHit starts for it; else 0 */
} MonHit;                /* 80 bytes */

typedef struct {
    uint8_t  id, gen;
    uint8_t  kind;       /* ME_* */
    uint8_t  killer;     /* player index of the last attacker (MON_NOBODY = unknown / a non-player) */
    uint16_t char_id;
    uint16_t flags;      /* v4: MEF_* */
    int32_t  x, y;       /* last authority position, Q12 */
} MonEvent;              /* 16 bytes */

typedef struct {
    uint8_t  id, gen;
    uint8_t  flags;      /* MRF_* */
    uint8_t  procs;      /* v8: the status conditions the hit inflicted (Combat_GetStatusProcMask in
                            Combat_ApplyDamageAndEffects, bits 0..6), for the attacker's own hits (not
                            MHF_COMPANION): its PC credits the status-skill XP */
    int32_t  damage;     /* HP the monster lost */
    uint32_t serial;     /* MonHit.serial */
} MonResult;             /* 12 bytes */

/* MK_PRESENCE = hdr + MonPresence, every 15 ticks from every PC in a world (unreliable), at once on a
 * flag change, and once with flags 0 for the OLD room when the authority leaves it ("bye"). */
typedef struct {
    uint8_t  flags;      /* MPF_* */
    uint8_t  stream;     /* player index whose monsters this PC shows (itself when MPF_AUTH), 0xFF none */
    uint8_t  cell;       /* v3, maze: 0x80 | the low nibble (cell type) of the sender's current maze cell */
    uint8_t  busy;       /* v9, from the authority: its room-clear count as the seal doors and the room-clear
                            check see it (live gates + kill list + event monsters, 254 at most), 255 = not
                            countable (gate_mng +100 countdown running); 0 = clear */
    uint8_t  reserved[4];
} MonPresence;           /* 8 bytes */

/* MK_GATES = hdr + u32 epoch + count x MonGate, every 30 authority ticks (unreliable) and reliably at a
 * handoff. Everything an adopter needs to rebuild the gate with Encounter_SpawnMonsterFromTemplate. */
typedef struct {
    uint8_t  id, gen;    /* 10/11, generation */
    uint16_t char_id;    /* the Gen entry's kind word (gate char) */
    uint16_t pattern;    /* behaviour work +8 (Gen pattern index = template +10) */
    uint16_t entry;      /* behaviour work +12 (entry in that pattern = template +12) */
    uint16_t x, y;       /* gate position, whole units (template +14 / +16) */
    uint16_t level;      /* gate stats +440 */
    uint8_t  ctrl;       /* gate control_flags & 0x24 */
    uint8_t  hidden;     /* gate scene node flag bit 0 */
    int32_t  hp, hp_max; /* gate stats +0 / +8 */
    uint8_t  wave[8];    /* work +0x38..+0x3F: ai_state, action_timer, wave quota, wave spawn index, pad */
    uint8_t  tail[5];    /* work +0xE0..+0xE4: kill quota target, engaged count, state flags, ramp, paralyzed */
    uint8_t  reserved[3];
    uint8_t  spawn[80];  /* work +0x40..+0x8F: this wave's 10 spawn-slot records */
} MonGate;               /* 120 bytes */

/* MK_HANDOFF (to = the next authority) = hdr + MonHandoff, reliable, after a final reliable MK_STATES
 * and MK_GATES: "I stop simulating this room now (paused); you continue epoch `epoch`". */
typedef struct {
    uint32_t epoch;
    uint8_t  flags;      /* MPF_SPAWNED, MHOF_ASKED */
    uint8_t  reserved[3];
} MonHandoff;            /* 8 bytes */
#define MHOF_ASKED      0x80   /* v9: the receiver asked for the place (MK_WANT): it adopts at once, whoever
                                  else is on the place */

/* MK_TAME (to = the authority) = hdr + MonTame, reliable: a mirror PC fed/petted a mirror. */
typedef struct {
    uint8_t  id, gen;
    uint8_t  kind;       /* MT_* */
    uint8_t  item_level; /* item record +4 */
    uint16_t item;       /* item record +0 & 0x7FF (MT_ITEM) */
    uint16_t giver_level;/* the giver's stats +440 (the roll's level-gap term) */
    uint32_t reserved;
} MonTame;               /* 12 bytes */

/* MK_ITEM (v5, to = the authority) = hdr + MonItem, reliable: an item this player threw touched a mirror
 * (v7: or this player gave it to a mirror in hand, MIF_GIVEN).
 * The authority runs what Combat_IsImmuneToHit's monster branch runs on its real monster (Item_UseOnActor,
 * then the tame roll; a MK_TAME_RESULT goes back for ids 0..9); the thrower's PC spends the item. */
typedef struct {
    uint8_t  id, gen;
    uint16_t giver_level;/* the thrower's stats +440 (the tame roll's level-gap term) */
    uint32_t innate;     /* the item actor's +180 status word (Item_UseOnActor ORs it into the victim's) */
    uint8_t  rec[28];    /* the item actor's +380 item record (u16 id | charges, +4 level, ...) */
    uint8_t  flags;      /* v7: MIF_* */
    uint8_t  reserved[3];
} MonItem;               /* 40 bytes */
#define MIF_GIVEN       0x01   /* v7: hand-fed (Player_TickFieldInteraction's give), not thrown: the give
                                  path's checks, no hit sound */

/* MK_TAME_RESULT (to = the giver) = hdr + MonTameResult, reliable */
typedef struct {
    uint8_t  id, gen;
    int16_t  roll;       /* MonsterTame_RollAttemptWithItem: -1 invalid, 24..179 refused, 192 tamed */
    uint32_t reserved;
} MonTameResult;         /* 8 bytes */

/* MK_VIS (v4) = hdr + count x MonVis, unreliable, every VIS_EVERY authority ticks for tracked monsters
 * of the species whose post-tick draws something (see DESIGN.md section 10, "Species visuals"). The
 * mirror applies only the visual part; no post-tick gameplay code runs on a mirror. */
#define MVF_PHASE       0x01   /* phase is valid (Crystal Mammoth 205/206 progressive-damage tick) */
#define MVF_BONES       0x02   /* bones is valid (Ancient Bone 222 part visibility) */
#define MVF_TINT        0x04   /* tint is valid (Heaven's Gate 246..248 four-part RGB) */
#define MVF_SPIKE       0x08   /* control 0x80000 (spike armour / part-flash state) */
#define MVF_SPIKE_VALID 0x10   /* this actor's control 0x80000 state is present, including when clear */
typedef struct {
    uint8_t  id, gen;
    uint8_t  flags;      /* MVF_* */
    uint8_t  phase;      /* AI ctx +184 (0..9): the secondary animation's time, model +400 */
    uint16_t bones;      /* 14 bits: model mesh-mask bits named by the exe's byte table +0x4BB790 */
    uint8_t  tint[12];   /* model floats [234..236], [231..233], [243..245], [246..248] x 255 */
    uint8_t  reserved[2];
} MonVis;                /* 20 bytes */

/* ---------------------------------------------------------------- maze runs and places (v3) */
/* The inputs of one dungeon run (Dungeon_SpawnTaskAndInitForArea's writes into the "dung" work),
 * agreed per (host daily seed, dungeon area): the first PC to enter proposes its values, the host
 * keeps the first one it sees and broadcasts it (MRUN_CANON); every PC that enters later uses it. */
#define MRUN_VALID     0x01
#define MRUN_CANON     0x02    /* decided by the host */
typedef struct {
    uint32_t day_seed;   /* g_calendarDailyRandomSeed (host-only synced region) when the run started */
    uint16_t mode;       /* g_currentBossState_modeFlag: the dungeon area */
    uint8_t  flags;      /* MRUN_* */
    uint8_t  cell;       /* MsgPlace only, any flags: 0x80 | type of the sender's current maze cell (its
                            index is place & 0xFF): a populated cell is marked on every PC of that floor */
    uint32_t seed;       /* dung work +144 / +152 (the layout LCG) */
    uint32_t rooms_q12;  /* +160 room count (Rosary = hard mode: 4096) */
    uint32_t grow;       /* +164: lo16 per-floor room growth, hi16 floor countdown */
    uint32_t level;      /* +176: lo16 base level (party levels in the default area), hi16 final boss */
    uint16_t run;        /* v4: run number of (day, area), 1.. (seed = hash(day, area, run)) */
    uint16_t reserved;
} MonMazeRun;            /* 28 bytes */

/* M_PLACE (new proto message, mp.c): where a player is, and maze run records. Reliable, to every
 * player in the session regardless of room (guest -> host, the host relays to the other guests).
 * mp.c fills type/from, keeps s_peer[from].place = place for its same-map test, and passes the
 * message to monsters_on_place(). */
typedef struct {
    uint8_t    type;     /* M_PLACE */
    uint8_t    from;     /* sender's player index (the host overwrites it when relaying) */
    uint16_t   room;     /* sender's g_currentRoomId */
    uint32_t   place;    /* sender's monsters_place_key() */
    MonMazeRun run;      /* flags 0 = no record in this message */
    uint16_t   in_mode;  /* v4: the dungeon area of the run this PC is on a floor of (in_run 0 = none) */
    uint16_t   in_run;   /* v4: that run's number: players entering the area while it is non-zero join it */
} MsgPlace;              /* 40 bytes */
#pragma pack(pop)

typedef char mon_state_size_check[(sizeof(MonState) == 48) ? 1 : -1];
typedef char mon_hit_size_check[(sizeof(MonHit) == 80) ? 1 : -1];
typedef char mon_hdr_size_check[(sizeof(MonMsgHdr) == 12) ? 1 : -1];
typedef char mon_gate_size_check[(sizeof(MonGate) == 120) ? 1 : -1];
typedef char mon_place_size_check[(sizeof(MsgPlace) == 40) ? 1 : -1];
typedef char mon_vis_size_check[(sizeof(MonVis) == 20) ? 1 : -1];
typedef char mon_event_size_check[(sizeof(MonEvent) == 16) ? 1 : -1];
typedef char mon_item_size_check[(sizeof(MonItem) == 40) ? 1 : -1];

/* ---------------------------------------------------------------- API (mp.c) */
/* Once, after pvp_install() and puppet_install(). msg_type = the proto enum value M_MONSTER that
 * every monster message starts with; pvp_ok = what pvp_install() returned (without pvp.c's patched
 * pair-handler call a local hit would run Combat_ResolveHit on a mirror, so 0 disables sharing).
 * Verifies code bytes, hooks the two target-pick call sites and the three tame call sites, and
 * registers the pair-handler callback with pvp.c. 0 = shared monsters disabled. */
int  monsters_install(uint8_t msg_type, int pvp_ok);
/* Every frame on the game thread (mp.c tick hook, before Task_RunTickChain), AFTER puppet_tick()
 * and pvp_tick()/pvp_frame(). Also call it in mode=local. */
void monsters_tick(void);
/* An M_MONSTER message arrived; from_player = the original sender's player index (on the host:
 * the peer; on a guest: the host-filled MonMsgHdr.from). */
void monsters_on_message(int from_player, const uint8_t *msg, int len);
/* Wherever mp.c calls puppet_world_unloading(): forget mirrors and tracking, touch nothing. */
void monsters_world_unloading(void);
/* A player left the session. */
void monsters_forget_player(int player);
/* 0 (default) = every player on the map gets the kill XP and rolls its own drops (party rule);
 * 1 = only the killer's PC does (the authority still gets Prince Points for a remote kill). */
void monsters_set_loot_rule(int killer_only);
/* mode=local test: loop this PC's own monster stream back as mirrors shifted by dx_q12, with the
 * echo puppet (peer 1) as the "other player". In echo mode Ctrl+F7 simulates "the authority left"
 * (real monsters removed, the mirrors adopted) and Ctrl+F8 a pause handoff (real monsters turned into
 * mirrors in place, adopted back 60 ticks later). 0 = off. */
void monsters_local_echo(int on, int32_t dx_q12);

/* v3: the place key of this PC's current position: 0 outside the procedural dungeon (rooms are
 * places), else (run/floor/layout hash << 8) | cell index. Two players are on the same map when
 * their room ids AND place keys are equal (mp.c peer_on_my_map). */
uint32_t monsters_place_key(void);
int      monsters_peer_here(int p);   /* player p is on this PC's place (fresh presence) */
/* v3: every tick, in a loop until it returns 0: 1 = send *out (type and from filled by mp.c) as
 * M_PLACE, reliable, to every other player. Fires on a place change, every 60 ticks, and for every
 * maze run record this PC proposes (guest) or decides (host). */
int  monsters_place_poll(MsgPlace *out);
/* v3: an M_PLACE arrived (after mp.c stored the place and, on the host, relayed it). */
void monsters_on_place(int from_player, const uint8_t *msg, int len);

/* v4 (events.c): is another player's boss fight running on this PC's place? 1 = yes (a streamed
 * boss, a boss mirror or a peer's MPF_BOSS presence), 2 = the streamed boss was killed here on this
 * visit, 0 = no, -1 = not known yet (just arrived while other players are on this map). A boss
 * room's intro scene runs without its cutscene part when this is > 0. */
int  monsters_boss_fight_state(void);
/* noescape: a boss fight runs in this PC's room right now, whoever runs it: 1 = one of this PC's own live
 * bosses (HP > 0), a live boss mirror, a streamed boss still waiting for its mirror, or another player on
 * this room streaming a live boss (MPF_BOSS); 0 = none or not known (monster sync off) */
int  monsters_boss_active(void);

/* npcs.c: this PC's role on its current place, which is also its villager role: 0 = off (arriving,
 * fading, no world, echo test), 1 = authority, 2 = mirror; *stream_from = the player index a mirror
 * follows (-1 otherwise). */
int  monsters_place_role(int *stream_from);
/* requests.c: 1 = the actor is one of this PC's mirrors (its entry lives until the actor's destroy, so
 * this also holds inside the defeat cleanup of a killed mirror) */
int  monsters_is_mirror_actor(const void *actor);
/* grounditems.c: shared boss drop mode: 0 = unrelated/local, 1 = canonical roll, 2 = suppress mirror.
 * Cleared after cleanup or world unload; a bound story-boss marker can survive promotion. */
int  monsters_boss_drop_mode(const void *actor);
void monsters_boss_drop_done(const void *actor);
/* monspawn.c, every tick: on a mirror, a plain mirror of a scene's monster (MSF_EVENT) gives way to
 * this PC's own copy (monspawn_own_event_monsters) once one exists and no scene runs here. */
void monsters_event_tick(void);
/* v9, monspawn.c, every tick on a mirror while this PC's town-event / quest / story scene has a live
 * fight here (monspawn_scene_fight): asks the authority for the place (MK_WANT, at most every 60 ticks). */
void monsters_want_place(void);
/* v11, monspawn.c (event-actor stream): 1 = monsters.c streams `actor` (tracked on an authority) or shows
 * it as a mirror (a bound own copy): the scene-fight rules own it, the visual stream leaves it out */
int  monsters_actor_shared(const void *actor);
/* puppet.c (PuppetState v5): map a carried player to a tracked monster. `monsters_carrier_key` resolves a
 * local monster actor; `monsters_grab_carrier_key` resolves an active forwarded grab on this victim; the mirror
 * or authority actor for that (id, generation) is returned by monsters_carrier_actor. */
int  monsters_carrier_key(const void *actor, uint8_t *id, uint8_t *gen);
int  monsters_grab_carrier_key(const void *victim, uint8_t *id, uint8_t *gen);
void *monsters_carrier_actor(uint8_t id, uint8_t gen);
int  monsters_has_boss_char(uint32_t chr);
/* v11, monspawn.c: send hdr(MK_EACTORS, to everyone on this place, count) + payload, unreliable (echo mode:
 * looped back into monspawn_on_actors). 0 = not sent (shared monsters off, no world) */
int  monsters_send_actors(const void *payload, int len, uint8_t count);
/* v11: 1 = the mode=local echo runs (*dx = its x shift, Q12) */
int  monsters_echo(int32_t *dx);

/* ---------------------------------------------------------------- needed from mp.c (existing) */
int  mp_map_authority(void);    /* 1: no lower player index on this map (v2: only RF4MP_MON_FORCE_MIRROR uses it) */
int  mp_map_others(void);       /* number of OTHER players in the field on this PC's current map */
int  mp_player_index(void);     /* this PC's player index (0 = host) */
int  mp_world_ready(void);      /* a save is loaded and the first arrival finished (mp.c world_ready()) */
void mp_monster_send(int reliable, const void *msg, int len);   /* to every other player on this map */
int  mp_player_room(int i);     /* hpscale: the room player i is in, -1 when not in the world (counts the session's players) */
