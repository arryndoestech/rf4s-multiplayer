/* locks.c: one player per shared container at a time (see DESIGN.md section 9).
 *
 * Containers are the shared item pages under *g_itemDatabase (+0xE6EED0), named by page index:
 * 3 fridge, 4 storage chest, 5 bookshelf, 6 weapon rack, 7 wardrobe, 8 tool box, 9 shipping bin,
 * 10 shop box. A lock request carries a bit mask (bit = 1 << page index).
 *
 * The host owns the lock table (its own requests go through the same table, synchronously).
 * Game side:
 *   - container menus and craft stations (script op 375/376) wait in the script for the grant
 *     (the op returns "not done" for a few frames) and are refused when another player holds the box;
 *   - quest item takes (script op 428) wait until every shared box is free;
 *   - a villager buying from the Shop Box (script op 659 sub-op 1..7) holds the shop box for the sale;
 *   - "throw the held item into a box" deposits are executed by the host (guests forward them);
 *   - Inventory_CollectAllPages only lists boxes this PC holds, so crafting and the bag-full
 *     unequip fallback never touch a box someone else has open.
 * All entry points run on the game thread (mp.c's tick hook). */
#pragma once
#include <stdint.h>

enum { LK_FRIDGE = 3, LK_STORAGE, LK_BOOKSHELF, LK_WEAPONS, LK_WARDROBE, LK_TOOLS, LK_SHIPPING, LK_SHOPBOX };
#define LK_BIT(c)      ((uint16_t)(1u << (c)))
#define LK_ALL         ((uint16_t)0x07F8)   /* bits 3..10 */

/* Message types. Keep them clear of proto.h's enum (1..8 today, pvp will take the next ones).
 * If you move these and the structs into proto.h, delete them here. */
enum { M_LOCK = 16, M_LOCKREPLY, M_DEPOSIT, M_DEPOSITBACK };

/* MsgLock.op */
enum { LK_RELEASE = 0, LK_ACQUIRE = 1 /* all or nothing */, LK_ACQUIRE_ANY = 2 /* the free subset */ };

#pragma pack(push, 1)
/* guest -> host, reliable. RELEASE gets no reply. */
typedef struct { uint8_t type; uint8_t seq; uint8_t op; uint16_t mask; } MsgLock;
/* host -> guest, reliable: the answer to one acquire (seq echoes MsgLock.seq; granted = 0 means refused) */
typedef struct { uint8_t type; uint8_t seq; uint16_t mask; uint16_t granted; } MsgLockReply;
/* M_DEPOSIT guest -> host: put this item into container `container` (the host runs
 * Inventory_AddItemToPage). M_DEPOSITBACK host -> guest: the part that did not fit (container), or the
 * whole item because another player has that box open (container | DEPOSIT_BUSY); the guest puts it back
 * into its bag. item = Save_Item_t (28 bytes; count = bits 11..15 of the first u16). */
#define DEPOSIT_BUSY 0x80
typedef struct { uint8_t type; uint8_t container; uint8_t item[28]; } MsgDeposit;
#pragma pack(pop)

void locks_install(void);       /* once, from mp_init (any mode but off); logs what it could not hook */
void locks_tick(void);          /* every frame from the tick hook, after pump_network */
/* Feed M_LOCK / M_LOCKREPLY / M_DEPOSIT / M_DEPOSITBACK here. Returns 1 if it was one of them. */
int  locks_on_message(int peer, const uint8_t *msg, int len);
void locks_player_left(int peer);   /* host: peer disconnected or went back to the title */
void locks_player_reloaded(int peer, int atTitle);   /* host: peer's M_LOADED (atTitle: slotFile < 0); a resync keeps what it holds */
void locks_reset(void);             /* this PC's world unloaded, or the session ended (guest: host left) */

/* Pieces of locks_on_message, for mp.c if it prefers to call them itself. */
void locks_host_handle(int player, uint16_t mask, int op, uint16_t *granted);  /* the host's table */
void locks_on_reply(uint8_t seq, uint16_t granted);                            /* guest */

uint16_t locks_held(void);      /* boxes this PC holds right now (debug / overlay) */

/* Provided by mp.c: queue a reliable, ordered message (guest: peer 0 = host). */
void mp_lock_send(int peer, const void *msg, int len);
