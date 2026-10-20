/* monsters.c: shared field/dungeon monsters (v2). See docs_monsters.md and DESIGN.md.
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
 * Bosses, story/event monsters, procedural-dungeon floors (maps 442..453) and any monster that no
 * gate spawned are never shared: each PC runs those itself. */
#pragma once
#include <stdint.h>

#define MON_VER        2       /* 2: epochs, presence, gates, handoff, taming, MonState.gate */
#define MON_IDS        12      /* 0..9 = kill-list monsters, 10..11 = gates */
#define MON_GATE_ID0   10
#define MON_PLAYERS    4       /* player indices 0..3 */

/* message kinds (MonMsgHdr.kind); every monster message travels as ONE proto type (M_MONSTER) */
enum { MK_STATES = 1, MK_EVENT, MK_HIT, MK_ATTACK, MK_RESULT,
       MK_PRESENCE, MK_GATES, MK_HANDOFF, MK_TAME, MK_TAME_RESULT };

/* MonState.flags */
#define MSF_GATE        0x01   /* a gate actor (id 10/11) */
#define MSF_HIDDEN      0x02   /* scene node hidden (invisible spawner, teleport blink) */
#define MSF_LOOP        0x04   /* model flags 0x4: the clip loops */
#define MSF_DYING       0x08   /* HP <= 0 on the authority (death knockback playing) */
#define MSF_UNTOUCHABLE 0x10   /* control_flags 0x20 (Combat_ResolveHit would reject hits) */
#define MSF_FRESH       0x20   /* spawned in the last 30 authority ticks: play the spawn puff */

/* MonHit.flags */
#define MHF_PROJECTILE  0x01   /* the attack volume belonged to a spell/projectile (owner flag 0x100) */
#define MHF_OWNER_BOOST 0x02   /* attacker misc_combat_flags 0x10000 */
#define MHF_COMPANION   0x04   /* the sender's companion landed it (credited to the sender's puppet) */

/* MonEvent.kind */
#define ME_KILL         1      /* died on the authority: run the defeat cleanup on the mirror */
#define ME_DESPAWN      2      /* left without dying (tamed, destroyed by the game): remove silently */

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
    uint16_t room;       /* sender's g_currentRoomId; receivers drop other rooms */
    uint8_t  count;      /* MK_STATES / MK_GATES: number of records */
    uint8_t  version;    /* MON_VER */
} MonMsgHdr;             /* 8 bytes */

/* MK_STATES = hdr + u32 authority tick + u32 epoch + count x MonState (unreliable; reliable once at a
 * handoff). The epoch names one simulation lineage: a fresh authority picks a new one, an adopter
 * keeps the old one, so (epoch, id, gen) names one monster across authorities. */
typedef struct {
    uint8_t  id, gen;    /* id 0..11 (see MON_IDS), generation of that id on the authority */
    uint16_t char_id;    /* actor +0x08 (rf3NpcParam row) */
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
    uint32_t status;     /* stats +172 status_flags (informational) */
} MonState;              /* 48 bytes */

typedef struct {         /* an AttackInfo, both directions: player -> monster (MK_HIT), monster -> player (MK_ATTACK) */
    uint8_t  id, gen;    /* the monster: the victim (MK_HIT) or the attacker (MK_ATTACK) */
    uint8_t  version;    /* MON_VER */
    uint8_t  flags;      /* MHF_* */
    uint16_t crit_q12;   /* attacker stats+72 (0 for projectiles); MK_ATTACK: unused (the mirror's own) */
    int16_t  anchor_x, anchor_y;   /* attack volume +0xB0 / +0xB2 (whole units) */
    uint16_t reserved1;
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
    uint8_t  reserved2[4];
} MonHit;                /* 80 bytes */

typedef struct {
    uint8_t  id, gen;
    uint8_t  kind;       /* ME_* */
    uint8_t  killer;     /* player index of the last attacker (MON_NOBODY = unknown / a non-player) */
    uint16_t char_id;
    uint16_t reserved;
    int32_t  x, y;       /* last authority position, Q12 */
} MonEvent;              /* 16 bytes */

typedef struct {
    uint8_t  id, gen;
    uint8_t  flags;      /* MRF_* */
    uint8_t  reserved;
    int32_t  damage;     /* HP the monster lost */
    uint32_t serial;     /* MonHit.serial */
} MonResult;             /* 12 bytes */

/* MK_PRESENCE = hdr + MonPresence, every 15 ticks from every PC in a world (unreliable), at once on a
 * flag change, and once with flags 0 for the OLD room when the authority leaves it ("bye"). */
typedef struct {
    uint8_t  flags;      /* MPF_* */
    uint8_t  stream;     /* player index whose monsters this PC shows (itself when MPF_AUTH), 0xFF none */
    uint8_t  reserved[6];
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
    uint8_t  flags;      /* MPF_SPAWNED */
    uint8_t  reserved[3];
} MonHandoff;            /* 8 bytes */

/* MK_TAME (to = the authority) = hdr + MonTame, reliable: a mirror PC fed/petted a mirror. */
typedef struct {
    uint8_t  id, gen;
    uint8_t  kind;       /* MT_* */
    uint8_t  item_level; /* item record +4 */
    uint16_t item;       /* item record +0 & 0x7FF (MT_ITEM) */
    uint16_t giver_level;/* the giver's stats +440 (the roll's level-gap term) */
    uint32_t reserved;
} MonTame;               /* 12 bytes */

/* MK_TAME_RESULT (to = the giver) = hdr + MonTameResult, reliable */
typedef struct {
    uint8_t  id, gen;
    int16_t  roll;       /* MonsterTame_RollAttemptWithItem: -1 invalid, 24..179 refused, 192 tamed */
    uint32_t reserved;
} MonTameResult;         /* 8 bytes */
#pragma pack(pop)

typedef char mon_state_size_check[(sizeof(MonState) == 48) ? 1 : -1];
typedef char mon_hit_size_check[(sizeof(MonHit) == 80) ? 1 : -1];
typedef char mon_hdr_size_check[(sizeof(MonMsgHdr) == 8) ? 1 : -1];
typedef char mon_gate_size_check[(sizeof(MonGate) == 120) ? 1 : -1];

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

/* ---------------------------------------------------------------- needed from mp.c (existing) */
int  mp_map_authority(void);    /* 1: no lower player index on this map (v2: only RF4MP_MON_FORCE_MIRROR uses it) */
int  mp_map_others(void);       /* number of OTHER players in the field on this PC's current map */
int  mp_player_index(void);     /* this PC's player index (0 = host) */
int  mp_world_ready(void);      /* a save is loaded and the first arrival finished (mp.c world_ready()) */
void mp_monster_send(int reliable, const void *msg, int len);   /* to every other player on this map */
