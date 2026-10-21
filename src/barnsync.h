/* barnsync.c: barn and farm monsters shown where the host has them. See DESIGN.md ("Barn and farm
 * monsters").
 *
 * Every PC keeps one actor per g_MonsterFarmTable record on the map it is on (FarmMonsterMng_Tick
 * +0x1E4540 spawns them from the shared table into g_farmMonsterMng +0xE9ABE0, +256, 11 slots) and
 * simulates it itself. The host streams its barn-list actors (position, facing, clip) to the guests on
 * the same room and place; a guest's actor of the same record parks its own state tick and takes the
 * streamed transform and clip in a wrapped post-tick. Nothing is written into the monster table: the
 * record's own bytes (location, x/y, work state, "actor here") stay this PC's (k_monsterTableOwn), and
 * the game's own slot tick keeps running (despawn, map leave, emotes). While this PC's player interacts
 * with one (scene, talk, brush, give: the player is busy with it as its interaction target), when it
 * is in a party, ridden or knocked about, or the stream is stale, the local game drives it. */
#pragma once
#include <stdint.h>

#define M_BARN     42      /* message type, host -> guests on its room; clear of proto.h (1..15, 23, 25, 26, 35, 40),
                              locks.h (16..19), events.h (20..22), world.h (24), grounditems.h (27),
                              scriptsync.h (28, 29), chests.c (30), emotes.h (31), sharedfiles.h (32..34), chat.h (36) */
#define BARN_VER   1
#define BARN_MAX   11      /* g_farmMonsterMng +256: 11 slots */

/* BarnState.flags */
#define BSF_LOOP   0x01    /* model +8 bit 0x4: the clip loops */

#pragma pack(push, 1)
typedef struct {
    uint8_t  type;         /* M_BARN */
    uint8_t  version;      /* BARN_VER */
    uint8_t  from;         /* sender's player index (0: only the host sends) */
    uint8_t  count;        /* BarnStates that follow */
    uint16_t room;         /* sender's g_currentRoomId (offset 4: mp_monster_send sends by it) */
    uint16_t reserved;
    uint32_t place;        /* sender's monsters_place_key() */
    uint32_t tick;         /* sender's mp_tick() (the stamp) */
} BarnMsgHdr;              /* 16 bytes */

typedef struct {
    uint8_t  record;       /* g_MonsterFarmTable index (slot work +21 = actor +486) */
    uint8_t  flags;        /* BSF_* */
    uint16_t char_id;      /* actor +0x08 (species) */
    int32_t  x, y, z;      /* actor +0x58 / +0x5C / +0x50, Q12 */
    uint16_t facing;       /* actor +0x9C */
    uint16_t model_yaw;    /* actor +0xA2 */
    uint16_t anim;         /* actor +0x1D0: current clip (absolute file index) */
    int16_t  rate_q8;      /* model +384 x 256 */
    float    anim_time;    /* model +392 */
} BarnState;               /* 28 bytes */
#pragma pack(pop)

typedef char barn_hdr_size_check[(sizeof(BarnMsgHdr) == 16) ? 1 : -1];
typedef char barn_state_size_check[(sizeof(BarnState) == 28) ? 1 : -1];

/* ---------------------------------------------------------------- API (mp.c) */
/* Once at boot (after monsters_install). Checks the code bytes it relies on; 0 = off. RF4MP_NO_BARNSYNC=1 turns it off. */
int  barnsync_install(void);
/* Every frame on the game thread, in session_frame before the game's tick (not in mode=local). */
void barnsync_tick(void);
/* Every received message (peer = the network peer it came from); 1 = it was an M_BARN message. */
int  barnsync_on_message(int peer, const uint8_t *msg, int len);
