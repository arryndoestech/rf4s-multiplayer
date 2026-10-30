/* npcs.c: villagers (NPC record actors) shared per map. See DESIGN.md ("Villagers").
 *
 * Every PC runs its own villager schedules from the shared clock and flags. On each place the monster
 * authority (monsters.c, monsters_place_role) is also the NPC authority: it streams the state of every
 * villager actor it has on the map (NPC record +0x40, char ids 1..47, not in a party): position,
 * facing, clip (absolute file index + time + rate), hidden, busy. The other PCs on that place keep
 * their own villager actors (talk, gifts, shops and requests stay the game's own) but drive their
 * transform and clip from the stream through a wrapped post-tick; a villager the authority does not
 * have is hidden here, one it has and this PC lacks is spawned by the game's own schedule spawn.
 *
 * Talking: while this PC's player talks to (or gives to) a villager, that villager is left to the
 * local game, and the authority is told (NK_BUSY); the authority freezes its villager (schedule task
 * parked, idle pose, turned toward the talker's puppet) until the talk ends, so every PC sees it stop.
 *
 * Greetings and chats: a mirror's own schedule AI starts none for a villager it follows or hides; the
 * authority's voices and emote balloons ride in NK_STATES (NpcEvent) and play on the mirrors. A mirror's own
 * player walking up to a followed villager is greeted here (voice and emote, no gesture).
 *
 * Take-over: when this PC starts to drive a villager it followed (the authority left, the stream stopped,
 * nobody shares the world), the game re-plans its schedule from where it stands (Npc_ApplyScheduleState);
 * one spawned here for the stream stays.
 *
 * Parties: a villager in a player's party is that player's companion (companions.c shows it to the
 * others). The host keeps one owner per villager (NK_PARTY in, NK_OWNERS out); every PC hides its own
 * town copy of a villager another player owns; a PC that recruited a villager someone else already
 * owned sends it home with the game's own party removal (Companion_SyncToScene).
 *
 * Scene cast (DESIGN.md section 10b, castrules.h): a villager a scene of this PC's own addresses is this
 * PC's (the local game drives it) while the scene, its chain or a hold it left lasts; the host keeps one
 * owner per villager (NK_CLAIM in, NK_CLAIMS out); the owner streams it to the players on its map even
 * as a mirror (NK_STATES with NpcStatesHead.cast = 1), they show the owner's version, and nobody else can
 * start a talk with it meanwhile. */
#pragma once
#include <stdint.h>

#define NPC_VER        2       /* 2: scene cast (NK_CLAIM / NK_CLAIMS, cast streams, NSF_EMOTE) */
#define NPC_CHARS      48      /* record table size; villagers are 1..47 */
#define NPC_MAX_STATES 24      /* per NK_STATES message */

/* message kinds (NpcMsgHdr.kind); every NPC message travels as ONE proto type (M_NPC) */
enum { NK_STATES = 1,          /* authority -> place, unreliable */
       NK_BUSY,                /* talker -> authority (to), reliable */
       NK_PARTY,               /* guest -> host, reliable: my party's villagers */
       NK_OWNERS,              /* host -> every guest, reliable: who has which villager */
       NK_ROOMS,               /* guest -> host, host -> every guest (its own and each guest's), reliable: villager rooms */
       NK_CLAIM,               /* guest -> host, reliable: the villagers my scenes hold (NpcClaim) */
       NK_CLAIMS,              /* host -> every guest, reliable: one owner per claimed villager (NpcClaims) */
       NK_PLACES };            /* host -> every guest, unreliable, every second: the host's villager placements (NpcPlace) */

/* NpcState.flags */
#define NSF_HIDDEN     0x01    /* node hidden / control 0x4 (a script hid it) */
#define NSF_LOOP       0x02    /* node flags 0x4: the clip loops */
#define NSF_BUSY       0x04    /* talking with a player (busy_with), or held for one, or in its scene */
#define NSF_EMOTE      0x08    /* an emote balloon is up: actor +0x140 set and +0x23C bit 0x20 clear */

#define NPC_NOBODY     0xFF

#pragma pack(push, 1)
typedef struct {
    uint8_t  type;       /* M_NPC */
    uint8_t  kind;       /* NK_* */
    uint8_t  from;       /* sender's player index (the host rewrites it when relaying) */
    uint8_t  to;         /* addressee's player index, NPC_NOBODY = everyone it reaches */
    uint16_t room;       /* sender's g_currentRoomId (mp.c relays NK_STATES / NK_BUSY by it, offset 4) */
    uint8_t  count;      /* NK_STATES: records that follow */
    uint8_t  version;    /* NPC_VER */
    uint32_t place;      /* sender's monsters_place_key() */
} NpcMsgHdr;             /* 12 bytes, the layout of MonMsgHdr */

/* NK_STATES = hdr + NpcStatesHead + count x NpcState. Sent every NPC_SEND_EVERY ticks while another
 * player is on the place, with the villagers whose state changed; every NPC_FULL_EVERY ticks all. */
typedef struct {
    uint32_t tick;       /* authority tick (stamp) */
    uint64_t roster;     /* bit c = villager c is on the map on the authority (streamed) */
    uint8_t  full;       /* 1 = every rostered villager is in this message */
    uint8_t  events;     /* NpcEvents after the states (0 from builds before 2026-10-21, whose receivers ignore them) */
    uint8_t  cast;       /* 0 = the place authority's stream; 1 = a scene owner's stream of the villagers it owns
                            (sent while it is not the authority; its own tick clock, roster = those villagers) */
    uint8_t  reserved;
} NpcStatesHead;         /* 16 bytes */

typedef struct {
    uint8_t  char_id;    /* record index 1..47 = actor +0x08 */
    uint8_t  flags;      /* NSF_* */
    uint8_t  busy_with;  /* player index (NSF_BUSY), else NPC_NOBODY */
    uint8_t  outfit;     /* actor +0x1E8 outfit variant + 1 (Actor_ApplyNpcOutfitVariant +0xA49B0), 0 = not sent
                            (was reserved and 0 before 2026-10-21: an older sender's villagers keep the local outfit) */
    int32_t  x, y;       /* actor +0x58 / +0x5C, Q12 */
    int32_t  z;          /* actor +0x50 height, Q12 */
    int32_t  depth;      /* actor +0x60, Q12 */
    uint16_t facing;     /* actor +0x9C */
    uint16_t model_yaw;  /* actor +0xA2 */
    uint16_t anim;       /* actor +0x1D0: current clip (absolute file index) */
    uint16_t action_state; /* actor +0x1CC */
    float    anim_time;  /* model +392 */
    int16_t  rate_q8;    /* model +384 x 256 */
    uint16_t scale;      /* actor +0x88 (informational) */
    uint16_t model_res;  /* actor +0x1D8 (informational: the outfit travels as `outfit`) */
    uint16_t held_item;  /* item id the villager holds (actor +0x108 an item actor: its record +380 & 0x7FF), 0 none */
} NpcState;              /* 40 bytes */

/* NK_STATES trailer: hdr.events x NpcEvent after the states. A greeting or chat of the authority's
 * schedule AI (a voice or an emote balloon over a villager); each goes out in NEV_SENDS messages in a
 * row (the channel is unreliable), and the mirrors play it once (seq) when their play clock reaches tick. */
enum { NEV_VOICE = 1,    /* value = sound id: Sfx_PlayAtWorldPos (+0xA4770) at the villager */
       NEV_EMOTE };      /* value = emote icon: Actor_ShowEmote (+0xA52E0) on the villager */
typedef struct {
    uint8_t  char_id;
    uint8_t  kind;       /* NEV_* */
    uint16_t seq;        /* per authority, +1 per event */
    uint32_t value;
    uint32_t tick;       /* the authority's tick (the NK_STATES stamp clock) */
} NpcEvent;              /* 12 bytes */
#define NPC_MAX_EVENTS 8         /* per NK_STATES message */
/* NK_BUSY (to = the authority) = hdr + NpcBusy: my player talks with villager char_id (on 1), or
 * stopped (on 0). Re-sent every 60 ticks while it lasts. */
typedef struct {
    uint8_t  char_id;
    uint8_t  on;
    uint16_t reserved;
    uint32_t seq;
} NpcBusy;               /* 8 bytes */

/* NK_PARTY (guest -> host) = hdr + NpcParty: the villagers in my party (g_playerActor[1..2], char
 * 1..47, status 0x200). On every change and every 300 ticks. */
typedef struct {
    uint64_t mask;       /* bit c */
    uint16_t seq;        /* +1 per change */
    uint16_t reserved;
} NpcParty;              /* 12 bytes */

/* NK_OWNERS (host -> every synced guest) = hdr + NpcOwners. On change and every 300 ticks. */
typedef struct {
    uint8_t  owner[NPC_CHARS];  /* player index with villager c in its party, NPC_NOBODY = none */
    uint16_t ack[4];            /* newest NpcParty.seq the host applied, per player (host = its own) */
} NpcOwners;             /* 56 bytes */

/* NK_ROOMS = hdr + NpcRooms: where player `who`'s game has each villager, as Npc_GetCurrentScheduleId
 * (+0x227230) reads it (record +64 actor's +0x54, else record room +188). Every PC sends its own to the host
 * every 60 ticks and on change (at most every 20); the host sends its own and relays each guest's to every
 * guest. Used to answer the "where is X" script ops for a villager hidden here (npcs.c, rooms_swap). */
#define NPC_ROOM_UNKNOWN 0xFFFF
typedef struct {
    uint8_t  who;               /* whose view (player index) */
    uint8_t  reserved;
    uint16_t seq;               /* +1 per send of `who` */
    uint64_t shown;             /* bit c: on who's map and shown there (town villager, not hidden by the sync or a script) */
    uint64_t party;             /* bit c: in who's party (room = who's room) */
    uint16_t room[NPC_CHARS];   /* NPC_ROOM_UNKNOWN: no answer (no record, being removed, hidden by the sync on who's map) */
} NpcRooms;              /* 116 bytes */

/* NK_CLAIM (guest -> host) = hdr + NpcClaim: the villagers this PC's scenes hold now (castrules.h), on every
 * change and every CLAIM_RESEND ticks; the host drops a guest's claims not refreshed for CLAIM_TIMEOUT.
 * hdr.room = the sender's room. */
typedef struct {
    uint64_t mask;              /* bit c */
    uint64_t active;            /* bit c: a scene of the sender runs with it now (not only a hold it left) */
    uint16_t seq;
    uint16_t reserved;
    uint16_t room[NPC_CHARS];   /* villager c's room on the sender (actor +0x54, else record +188), claimed ones */
} NpcClaim;              /* 116 bytes */

/* NK_CLAIMS (host -> every guest) = hdr + NpcClaims, on change and every CLAIM_RESEND ticks. */
typedef struct {
    uint64_t active;            /* bit c: its owner's scene runs with it now (others cannot start a talk with it) */
    uint8_t  owner[NPC_CHARS];  /* player index whose scene owns villager c, NPC_NOBODY none */
    uint16_t vroom[NPC_CHARS];  /* villager c's room on its owner's PC */
    uint16_t proom[4];          /* each player's room as of its last claim (0xFFFF unknown) */
} NpcClaims;             /* 160 bytes */
/* NK_PLACES = hdr + count x NpcPlace (hdr.count, at most NPC_MAX_PLACES): where the host's schedule has each
 * villager, from its record. Every PLACES_EVERY ticks in two messages (1..24, 25..47). A guest copies them into
 * the records of its villagers that have no actor on its map and are nobody's (party, scene, held talk): the
 * schedule then runs on from the host's spot, and NpcSchedule_TickActorSpawnAndPlace (+0x22BDF0) spawns the
 * villager at +192/+196 once +188 is the guest's room. Each PC's schedule otherwise ran on its own record, and
 * a villager could be on two maps (or none) depending on who looked (2026-10-29). */
typedef struct {
    uint8_t  char_id;
    uint8_t  moving;     /* record +20 bit 0x08 */
    uint16_t room;       /* record +188 */
    int32_t  x, y;       /* record +192 / +196, Q12 */
    uint16_t facing;     /* record +200 */
    uint16_t delay;      /* record +212 */
    uint8_t  move[20];   /* record +72..+91: the move command (Npc_StartMoveTowards +0x225A90) */
} NpcPlace;              /* 36 bytes */
#define NPC_MAX_PLACES 24
#pragma pack(pop)

typedef char npc_place_size_check[(sizeof(NpcPlace) == 36) ? 1 : -1];
typedef char npc_hdr_size_check[(sizeof(NpcMsgHdr) == 12) ? 1 : -1];
typedef char npc_head_size_check[(sizeof(NpcStatesHead) == 16) ? 1 : -1];
typedef char npc_state_size_check[(sizeof(NpcState) == 40) ? 1 : -1];
typedef char npc_owners_size_check[(sizeof(NpcOwners) == 56) ? 1 : -1];
typedef char npc_event_size_check[(sizeof(NpcEvent) == 12) ? 1 : -1];
typedef char npc_rooms_size_check[(sizeof(NpcRooms) == 116) ? 1 : -1];
typedef char npc_claim_size_check[(sizeof(NpcClaim) == 116) ? 1 : -1];
typedef char npc_claims_size_check[(sizeof(NpcClaims) == 160) ? 1 : -1];
#define NPC_MSG_MAX (int)(sizeof(NpcMsgHdr) + sizeof(NpcStatesHead) + NPC_MAX_STATES * sizeof(NpcState) \
                          + NPC_MAX_EVENTS * sizeof(NpcEvent))   /* 1084 */
typedef char npc_msg_size_check[(NPC_MSG_MAX <= 1188) ? 1 : -1];   /* NET_MAX_UNREL (net.h): NK_STATES is unreliable */

/* ---------------------------------------------------------------- API (mp.c) */
/* Once, after monsters_install(), puppet_install() and companions_install(). msg_type = M_NPC.
 * Checks the code bytes of every function used; 0 = villager sync disabled. */
int  npcs_install(uint8_t msg_type);
/* Every frame on the game thread, in session_frame after monsters_tick() (not in mode=local). */
void npcs_tick(void);
/* An M_NPC message arrived; from_player = the original sender's player index. */
void npcs_on_message(int from_player, const uint8_t *msg, int len);
/* Wherever monsters_world_unloading() is called: forget everything, touch nothing. */
void npcs_world_unloading(void);
void npcs_presave(void);                 /* before a save: the records hold this PC's own schedule */
/* A player left the session or went back to the title (host: its party claims end). */
void npcs_forget_player(int player);

/* companions.c: 1 = this PC's own town copy of villager c is hidden by the sync (another player has c
 * in its party, or the map authority does not have c on this map): show the remote companion. */
int  npcs_villager_hidden(uint16_t c);

/* Scene cast: player index whose scene owns villager c and drives it on this map now (this PC shows that
 * player's version), else -1. For a "busy with Player N" check (talks are refused here by npcs.c). */
int  npcs_scene_owner(uint16_t c);

/* ---------------------------------------------------------------- needed (existing) */
int  monsters_place_role(int *stream_from);   /* monsters.c: 0 off, 1 authority, 2 mirror (+ whose stream) */
uint32_t monsters_place_key(void);
int  monsters_peer_here(int p);                 /* monsters.c: player p is on this place (fresh presence) */
int  mp_player_index(void);
int  mp_world_ready(void);
int  mp_map_others(void);
void mp_monster_send(int reliable, const void *msg, int len);   /* to the players on the header's room */
/* mp.c (new): a guest sends to the host; the host sends to every synced guest. Reliable. */
void mp_npc_send_all(const void *msg, int len);
