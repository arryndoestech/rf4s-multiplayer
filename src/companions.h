/* companions.c: the other players' companions and mounts on this PC. See DESIGN.md.
 *
 * Each PC streams up to 3 actors that walk with its player: g_playerActor[1] and [2] (villager or
 * tamed-monster companions) and, while riding, the mount (player +0x108) when it is not one of those.
 * The receiver shows each one as a "companion puppet": an actor made by the game's own
 * Actor_SpawnAtPos (villagers: Npc_BuildCharNpcActorTask, monsters: Actor_SpawnByCharId) that is in no
 * party array, no NPC record and no kill list, whose state tick is empty (no AI, no schedule), whose
 * post-tick only syncs the scene node (no physics, no hit volumes = no push, no damage, no talk) and
 * whose position, facing, model and clip come from the stream. A companion puppet exists only while
 * the sender's player puppet exists here (same map, in the field) and dies with it.
 *
 * v1 rules: a remote VILLAGER companion is not shown while that villager has its own actor on this
 * PC (NPC record +0x40 set: standing on this map, or this player's own companion); it is despawned
 * (not hidden) while a scene runs here. Char ids shown: 1..47 (villagers), 48..199 and 359..391
 * (monsters); bosses 200..253 and the event/special ranges 254..358 are skipped (their spawn paths
 * switch BGM, register kill aggregates or join the party).
 *
 * Barn monsters (CompState.farm_slot_p1, the g_MonsterFarmTable record) are one animal in a shared
 * barn. While another player has record r out (party slot or mount), a barn actor of r on this PC
 * (g_farmMonsterMng +256 slots) is "away": it is suspended (state tick empty, post-tick only hides
 * the node: no AI, no movement, no hit volumes = no talk, push or damage; destroy wrapped) and comes
 * back unchanged when the other player puts r away. A remote companion whose record is in THIS
 * player's own party is not shown (both took it out in the same window). Nothing is written to the
 * monster table or the save by the receiver. The host can return a leaving player's monsters to the
 * barn (companions_return_monsters). */
#pragma once
#include <stdint.h>

#define COMP_VER        2       /* 2: CSF_KO, CompState.emote */
#define COMP_MAX        3       /* party slots 1, 2 + a mount outside the party */
#define COMP_SEND_EVERY 2       /* sender ticks between messages (30 Hz) */

/* CompState.slot */
#define CSLOT_PARTY1    0       /* g_playerActor[1] */
#define CSLOT_PARTY2    1       /* g_playerActor[2] */
#define CSLOT_MOUNT     2       /* the ridden monster when it is in neither party slot */

/* CompState.flags */
#define CSF_HIDDEN      0x01    /* sender's actor node hidden (scene node flag bit 0) */
#define CSF_LOOP        0x02    /* model flags 0x4: clip loops */
#define CSF_MOUNT       0x04    /* the sender rides this actor (rider +0x10 bit 0x4000, rider +0x108 == it) */
#define CSF_VILLAGER    0x08    /* char id < 48 */
#define CSF_KO          0x10    /* stats +0 (HP) <= 0: knocked out (the pose itself is the streamed clip) */

/* CompState.emote: the actor's speech-bubble icon (+320, written by Actor_ShowEmote +0xA52E0) */
#define CEMO_ICON(e)    ((e) & 0x1F)    /* 0 = none / cleared, 1..28 */
#define CEMO_SEQ(e)     ((e) >> 5)      /* +1 (mod 8) each time the sender sees a new nonzero icon */

#pragma pack(push, 1)
typedef struct {
    uint8_t  slot;          /* CSLOT_* */
    uint8_t  gen;           /* sender: +1 whenever the actor in this slot changes (receiver respawns) */
    uint16_t char_id;       /* actor +0x08 */
    int32_t  x, y;          /* actor +0x58 / +0x5C, Q12 */
    int32_t  z;             /* actor +0x50 height_off_z, Q12 */
    int32_t  depth;         /* actor +0x60 pos_z, Q12 */
    uint16_t facing;        /* actor +0x9C */
    uint16_t model_yaw;     /* actor +0xA2 */
    uint16_t anim;          /* actor +0x1D0 current clip archive (absolute file index) */
    uint16_t action_state;  /* actor +0x1CC */
    float    anim_time;     /* model +392 */
    int16_t  rate_q8;       /* model +384, Q8 */
    uint16_t scale;         /* actor +0x88 scale_x, Q12 */
    uint16_t model_res;     /* actor +0x1D8 attached model file index (outfit / swimsuit / tame variant) */
    uint16_t model_base;    /* actor +0x220 */
    uint16_t anim_base;     /* actor +0x222 */
    uint16_t outfit;        /* actor +0x1E8 */
    uint16_t weapon;        /* stats +180 (villagers only; monsters build their own at spawn) */
    uint16_t shield;        /* stats +182, bit 15 = suppressed */
    uint16_t accessory;     /* stats +184 */
    uint8_t  flags;         /* CSF_* */
    uint8_t  equip_hide;    /* PEQ_* (puppet.h) of the actor's three held models */
    int8_t   tile_x, tile_y;/* actor +0xCC / +0xD0 */
    uint8_t  farm_slot_p1;  /* barn monsters: g_MonsterFarmTable record (actor +486) + 1; 0 = none (villager, wild) */
    uint8_t  emote;         /* CEMO_ICON | CEMO_SEQ << 5 */
} CompState;                /* 56 bytes */

typedef struct {
    uint8_t  type;          /* proto message type (M_COMPANIONS) */
    uint8_t  from;          /* sender's player index (the host rewrites it when relaying) */
    uint16_t seq;           /* sender's tick counter (advances COMP_SEND_EVERY per message) */
    uint16_t map;           /* sender's g_currentRoomId */
    uint8_t  count;         /* entries that follow (0..COMP_MAX); length = 8 + count * 56 */
    uint8_t  version;       /* COMP_VER */
    CompState e[COMP_MAX];
} MsgCompanions;            /* 8 + 3 * 56 = 176 bytes max, sent with only `count` entries */
#pragma pack(pop)

typedef char comp_state_size_check[(sizeof(CompState) == 56) ? 1 : -1];
typedef char comp_msg_size_check[(sizeof(MsgCompanions) == 176) ? 1 : -1];
#define COMP_MSG_HDR 8

/* Once, after puppet_install(). Verifies code bytes; 0 = companion puppets disabled. */
int  companions_install(void);
/* Sender: fill *m for this PC (type/from left to mp.c). Returns the byte length to send (header +
 * count entries), 0 = nothing to send (not in a world). Call every COMP_SEND_EVERY frames. */
int  companions_capture(MsgCompanions *m);
/* Receiver: a message from puppet slot `peer` (1..3, same numbering as puppet_update). */
void companions_on_message(int peer, const MsgCompanions *m, int len);
/* Every frame on the game thread, AFTER puppet_tick() (also in mode=local). */
void companions_tick(void);
/* The live companion puppet in CSLOT_* `slot` (0..COMP_MAX-1) of player-puppet `peer` (1..PUPPET_MAX_PEERS),
 * or NULL (none, despawned / dying, task killed, companion puppets off). NULL from the despawn on; a
 * pointer is good for the rest of the frame (companions_tick runs before monsters_tick). */
void *companions_actor(int peer, int slot);
/* Wherever puppet_world_unloading() is called: forget everything, touch nothing. */
void companions_world_unloading(void);
/* Wherever puppet_forget_peer() is called. */
void companions_forget_peer(int peer);
/* Host only: player `peer` (puppet slot 1..3) disconnected or went back to the title (call it next to
 * locks_player_left, BEFORE companions_forget_peer). The barn monsters it last had out go home in the
 * shared monster table the way MonsterFarm_RecallCompanionAndRehome does it (flags &= ~0x970, home
 * room, and "spawned here" 0x80 cleared when no actor of it exists on the host), so they do not stay
 * "in a party" in the host's world and save. Records another player or the host has out are left alone.
 * Needs the player's companion stream (show_players on). */
void companions_return_monsters(int peer);
/* mode=local: capture own companions, delay `delay` ticks (0..60) and feed them to peer 1 shifted
 * by dx_q12 (use the same delay/dx as puppet_local_echo so a mount lines up with the echo rider).
 * Call once per frame before companions_tick(). on = 0 removes the echo. */
void companions_local_echo(int on, int delay, int32_t dx_q12);
