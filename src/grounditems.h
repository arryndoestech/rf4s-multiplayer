/* grounditems.c - shared ground items (DESIGN.md section 5, "Ground items").
 *
 * A ground item is an "item" actor (Item_SpawnVisualTask) resting on the map: task tick
 * Actor_TickFlyingProjectile_FallAndLand, no carrier (actor +0x108). Each PC has its own. An item
 * that lands on this PC because of THIS player (thrown or dropped from the hand, popped from a crop,
 * a rock, a stump, a chest or a sheared Wooly by this player's action) is announced to the host with
 * a network id (owner player, serial); the host keeps the table of live shared items and sends them
 * to every player on the same place (room + monsters_place_key), whose PCs spawn the same item with
 * the game's own ItemDrop_SpawnInWorld at the same spot.
 *
 * Item actors outlive map changes and nights (they keep their room), so items stay tracked per place
 * and the host's entries last until taken, gone or their owner leaves.
 *
 * Pickup is arbitrated by the host: the pickup press on a shared item asks the host first (the host's
 * own press is answered at once); the first claim wins, the winner's PC runs the game's pickup, and
 * every other copy is removed. Expiry or any other loss of a copy on the PC that has it removes it
 * everywhere. Search spots (the daily items SearchItemMng puts on a map) are each PC's own items at the
 * same spots; the host decides who picks one up (first claim wins) and the pickup removes it on every
 * PC (GI_SPOT). Maze floor items (spawned on the cell's authority only) and, with killer_loot, monster
 * kill drops (rolled on the killer's PC only) are shared like dropped items. Scripted drops, the
 * barn's items and the other monster drops are not shared (each PC keeps its own).
 * All entry points run on the game thread. */
#pragma once
#include <stdint.h>

#define M_GROUND   27      /* message type; clear of proto.h (1..15, 23, 25, 26), locks.h (16..19), events.h (20..22), world.h (24) */
#define GI_VER     4       /* 2: entries outlive map changes (no purge), GI_ENTER carries GIE_ALL and a serial;
                              3: search-spot pickups are host-arbitrated (GI_SPOT_CLAIM / _GRANT / _RELEASE);
                              4: carried furniture (GI_FURN_*) */

/* MsgGround.kind */
enum {
    GI_ENTER = 1,   /* guest -> host: I am settled on (room, place); room 0xFFFF = nowhere. The host answers with a
                       GI_SPAWN for every live item there (arg GIE_ALL: on every place), then a GI_ENTER with the
                       same serial and arg: the list is complete */
    GI_SPAWN,       /* owner -> host -> players on the place: a shared item at (x, y) with this record */
    GI_CLAIM,       /* guest -> host: may I pick up item (owner, serial)? */
    GI_GRANT,       /* host -> guest: the answer (arg = GIG_*) */
    GI_TAKEN,       /* guest -> host: picked up (the host removes it everywhere else) */
    GI_RELEASE,     /* guest -> host: granted but not picked up (the player moved on); the item is free again */
    GI_GONE,        /* guest -> host: my copy vanished on its own (expiry, water, eaten); remove it everywhere */
    GI_DESPAWN,     /* host -> guests: remove your copy (arg = GID_*) */
    GI_SPOT,        /* player -> host -> every other player: I picked up today's search-spot item at (x, y) on map
                       `room` (SearchItemMng's map id); place = the day's g_calendarDailyRandomSeed */
    GI_SPOT_CLAIM,  /* guest -> host: may I pick up the search-spot item at (room, place, x, y) as in GI_SPOT? */
    GI_SPOT_GRANT,  /* host -> guest: the answer (arg = GIG_*), same fields */
    GI_SPOT_RELEASE,/* guest -> host: granted but not picked up; the spot is free again */
    /* furniture (registry slot in `serial`): */
    GI_FURN_CLAIM,  /* guest -> host: may I lift it? (arg 1: I lifted it already, by another path: no answer) */
    GI_FURN_GRANT,  /* host -> guest: the answer (arg 1 granted, 0 someone else holds it) */
    GI_FURN_HELD,   /* host -> every guest: owner = who holds it now (0xFF free; then arg 1: put down at room / x / y) */
    GI_FURN_DOWN    /* holder -> host: my carry ended (arg 1: it rests at room / x / y; 0: never lifted) */
};
enum { GIG_GONE = 0, GIG_GRANTED = 1, GIG_CLAIMED = 2 };          /* GI_GRANT.arg */
enum { GIE_PLACE = 0, GIE_ALL = 1 };                               /* GI_ENTER.arg */
enum { GID_TAKEN = 1, GID_GONE = 2, GID_OWNER_LEFT = 3,           /* GI_DESPAWN.arg */
       GID_UNSHARED = 4 };     /* to the owner only: the host's table is full; keep it as a plain local item */

#pragma pack(push, 1)
typedef struct {
    uint8_t  type;          /* M_GROUND */
    uint8_t  kind;          /* GI_* */
    uint8_t  from;          /* sender's player index (the host checks it against the peer) */
    uint8_t  arg;           /* GI_GRANT: GIG_*; GI_DESPAWN: GID_*; GI_ENTER: GIE_* */
    uint16_t room;          /* g_currentRoomId of the item (GI_ENTER: of the sender; 0xFFFF = nowhere) */
    uint16_t ver;           /* GI_VER */
    uint32_t place;         /* monsters_place_key() (0 outside the maze) */
    uint32_t serial;        /* network id = (owner, serial); GI_ENTER: request serial (echoed in the answer) */
    uint8_t  owner;         /* player index that shared the item */
    uint8_t  reserved[3];
    int32_t  x, y;          /* actor +0x58 / +0x5C (Q12), after landing (tile-snapped by the game) */
    uint8_t  item[28];      /* Save_Item_t: actor +380 (u16 low 11 bits id, bits 11..15 count) */
} MsgGround;                /* 56 bytes, reliable */
#pragma pack(pop)
typedef char ground_msg_size_check[(sizeof(MsgGround) == 56) ? 1 : -1];

/* Once from mp_init (any mode but off). Checks the functions it calls or compares, hooks the
 * pickup call and the drop sites; returns 0 (and stays off) when the pickup hook is not in place. */
int  grounditems_install(void);
/* Every frame on the game thread (session_frame / local_frame, after monsters_tick), guarded.
 * local_echo (mode=local, RF4MP_GI_ECHO): every item this PC shares gets a second copy 32 units to
 * the right, as if another player had it, so spawn, claim and despawn run in one game. */
void grounditems_tick(int local_echo);
/* Feed every message here first (host: peer = the guest 1..3; guest: 0). Returns 1 if it was M_GROUND. */
int  grounditems_on_message(int peer, const uint8_t *msg, int len);
/* Host: a guest left the place it was on (M_LOADED: disconnected = 0) or the session (disconnected = 1:
 * its own items, on every place, are removed everywhere; its PC keeps them as plain local items).
 * M_LOADED keeps its items: after a resync it re-announces the ones it still has (those a long pause
 * left as plain items are reported gone first); after a reload its PC has none, the host's list puts
 * them back there and they are that player's own items again (the host's world decides). */
void grounditems_player_left(int peer, int disconnected);
/* Guest: a full snapshot of the host's world was applied (join, resync, the host's morning, a day
 * change). Its own items are announced again and the host's whole list is asked for; every tracked
 * item (copies and this player's own) the host no longer has is removed here. */
void grounditems_on_full_applied(void);
/* This PC stops sharing (Shift+F10, the host left): copies of other players' items are removed here,
 * this PC's own items stay as plain items. */
void grounditems_session_end(void);
/* The world was unloaded (title, reload): forget everything, touch nothing. */
void grounditems_reset(void);

/* desync.c (syncguard 2026-10-22): the shared items this PC lists on (room, place) -- the host its table, a
 * guest the copies and own shared items it tracks there (only its settled current place): their count and
 * the XOR of their mixed ids. 0 ok, -1 not sharing now. Read only. */
int  grounditems_place_digest(uint16_t room, uint32_t place, uint16_t *count, uint32_t *xr);
/* barnsync.c: share an item actor this PC just dropped (a barn produce roll that ran on this PC only)
 * once it rests, like a maze floor item. Does nothing while nobody shares the world. */
void grounditems_share_item(void *itemActor);
/* pvp.c's throw_hook, right after Item_ApplyThrowVelocity: this player threw the item actor. Its flight
 * is shown on the other players' PCs (M_FLIGHT 53, flight_logic.h; a visual-only item there), and where
 * it comes to rest it is shared like the carried item. Does nothing while nobody shares the world. */
void grounditems_on_throw(void *itemActor);

/* ---- provided by mp.c ---- */
void mp_ground_send(int peer, const void *msg, int len);   /* reliable, ordered (guest: peer 0 = host) */
void mp_ground_send_unreliable(int peer, const void *msg, int len);   /* the same, unreliable (items in flight) */
int  mp_peer_synced(int peer);                             /* that player shares this PC's world right now */
