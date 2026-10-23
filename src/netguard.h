/* netguard.h - checks for values that arrive from another player before they reach a game function
 * (DESIGN.md section 21.2, "Gameplay messages"). Pure C, header only.
 *
 * A peer can send any bytes with any message type. Lengths, counts and table indexes are checked where
 * each message is read; what is here are the value checks several modules share: item ids (the game's
 * item tables are indexed by them without a bound), animation times (a NaN reaches the clip sampler),
 * and a log line a peer can trigger at will (one per message would let it fill the log file). */
#pragma once
#include <stdint.h>

/* Item ids are 0..0x453: Item_GetItemIdCount (RF4S.exe+0x48CA0) returns 1108, Item_GetIconArchiveId
 * (+0x3AAA0) refuses ids >= 0x454, while Item_GetNameString (+0x38830), Item_PackSlotFields' metadata
 * copy path and Actor_EquipStartingItemByNpcParam (+0xD4630, g_itemDatabase->metadata[id & 0x7FFF])
 * index the tables unchecked. A slot's first word is the id (bits 0..10) and the count (bits 11..15). */
#define NG_ITEM_IDS 0x454

/* a single item id (no count bits) the game's tables have a row for; 0 = none is not one */
static __inline int ng_item_id_ok(uint32_t id) { return id > 0 && id < NG_ITEM_IDS; }

/* a 28-byte Save_Item_t: empty (count 0) or a real id. An empty slot may keep its id bits, so only a
 * slot that holds something is checked (Inventory_AddItemToPage +0x46640 treats count 0 as empty). */
static __inline int ng_item_slot_ok(const uint8_t *slot)
{
    uint16_t w = (uint16_t)(slot[0] | (slot[1] << 8));
    return (w >> 11) == 0 || (w & 0x7FF) < NG_ITEM_IDS;
}

/* an animation clip time from the network: a NaN or an infinity becomes 0 (honest times are frames of a
 * clip, finite; the comparisons are false for a NaN) */
static __inline float ng_clip_time(float t) { return (t > -1.0e9f && t < 1.0e9f) ? t : 0.0f; }

/* mp_log for a line a peer can trigger with every message: at most one per NG_LOG_GAP ms per call site */
#define NG_LOG_GAP 5000
#define NG_LOG_LIMITED(...) do { static unsigned long ngLast_; static int ngOnce_; unsigned long ngNow_ = GetTickCount(); \
    if (!ngOnce_ || ngNow_ - ngLast_ >= NG_LOG_GAP) { ngOnce_ = 1; ngLast_ = ngNow_; mp_log(__VA_ARGS__); } } while (0)
