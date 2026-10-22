/* rewardbox_logic.h - the pure decisions behind shared reward boxes (chests.c, DESIGN.md section 5
 * "Reward boxes"). No game memory is touched here, so tests/rewardbox_test.c runs it offline.
 *
 * Game layout (RF4S.exe, read in IDA):
 *   RewardPopup_SpawnAndMarkItemsDiscovered (+0x1ED4E0, from ops 457 / 458 / 459 / 462 and at map entry)
 *   spawns the box (char 143, Actor_SpawnFromSpawnDescriptor) at the record's x/y, keeps it in
 *   g_activeRewardPopupTask (+0xE9AC48) and, outside rooms 442..453, copies the record into
 *   g_lastRewardPopupRecord (+0xE9AE94, 120 B, inside the shared region `requests`):
 *     4 slots of 28 B: +0 u16 item (low 11 bits) | quantity << 11, +4 u8 level (low 4 bits);
 *     +112 u16 room (the player's actor +0x54), +114 u16 x, +116 u16 y (whole units).
 *   Map_OnEnter_QueueMapEvents (+0x1EE7C0, call +0x1EE916) spawns it again when the entered room is the
 *   record's and slot 0 holds an item. Opening it (WorldObject_OnBreakDropLoot +0x1662C0) drops the four
 *   items (shared drop site +0x16652C) and, when it is the active box, clears the record (+0x166554).
 *
 * A box is known by its spot, RbKey {room, x, y} (its slot 0 word rides along: op 460 AddRewardItem may
 * change the items after the box went up, RewardSlot_AddToInventoryAndQueuePopup +0x1ED7C0). On each PC a box is
 *   RB_OWN   - spawned fresh here (a scene of this PC's player: the record changed in that frame), or
 *   RB_WORLD - a copy of the shared record (spawned by chests.c, or by the game at map entry from a
 *              record that was already there).
 * A WORLD box follows the record: cleared = opened elsewhere (removed with the puff), another key =
 * replaced, as one PC's game replaces its box (removed silently). An OWN box is only removed by an
 * "opened" message with its key: a record overwritten by a concurrent write (two boxes within one sync
 * window, the judged contests' prizes) never takes a player's own prize away. */
#pragma once
#include <stdint.h>
#include <string.h>

#define RB_REC_SIZE     120
#define RB_REC_ROOM     112
#define RB_REC_X        114
#define RB_REC_Y        116
#define RB_SLOT_STRIDE  28
#define RB_SLOTS        4
#define RB_STABLE       15        /* frames the record must stay the same before a copy spawns */
#define RB_DONE_MAX     8
#define RB_DONE_TTL     20000     /* ms: an opened box's key is not spawned again from the record */

enum { RB_NONE = 0, RB_OWN = 1, RB_WORLD = 2 };
enum { RBA_NONE = 0, RBA_REMOVE = 1, RBA_DROP = 2, RBA_REFRESH = 3 };
enum { RBO_DETACHED = 0, RBO_SHARED = 1, RBO_GONE = 2 };

typedef struct { uint16_t room, x, y, item; } RbKey;
typedef struct { RbKey k; uint32_t at; uint8_t used; } RbDone;

typedef struct {
    int      seen, prevValid;     /* the record as seen in the last frame */
    RbKey    prev;
    uint32_t stable;              /* frames it has been unchanged */
    int      kind;                /* this PC's box: RB_NONE / RB_OWN / RB_WORLD */
    RbKey    key;
    RbDone   done[RB_DONE_MAX];
} RbState;

static __inline uint16_t rb_u16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
/* the same box: the same spot */
static __inline int rb_key_eq(const RbKey *a, const RbKey *b)
{
    return a->room == b->room && a->x == b->x && a->y == b->y;
}
/* the same box with the same first item (the opened list: a stale record of that box, not the next box
 * a later request puts on the same spot) */
static __inline int rb_key_same(const RbKey *a, const RbKey *b) { return rb_key_eq(a, b) && a->item == b->item; }
static __inline int rb_maze(uint16_t room) { return (uint16_t)(room - 442) <= 11; }

/* the record's key; 0 = no box recorded (slot 0 empty: the game's own test at map entry) */
static __inline int rb_key_of_record(const uint8_t *rec, RbKey *k)
{
    k->item = rb_u16(rec);
    k->room = rb_u16(rec + RB_REC_ROOM);
    k->x = rb_u16(rec + RB_REC_X);
    k->y = rb_u16(rec + RB_REC_Y);
    return (k->item & 0x7FF) != 0;
}

/* slot i of the record as the box's stats hold it (RewardPopup_SpawnAndMarkItemsDiscovered): item id at
 * stats +288 + 4i, the byte at +332 + i = level (low 4 bits) | quantity << 4 */
static __inline uint32_t rb_slot_item(const uint8_t *rec, int i) { return rb_u16(rec + RB_SLOT_STRIDE * i) & 0x7FFu; }
static __inline uint8_t rb_slot_byte(const uint8_t *rec, int i)
{
    return (uint8_t)((rec[RB_SLOT_STRIDE * i + 4] & 0xF) | ((rb_u16(rec + RB_SLOT_STRIDE * i) >> 11) << 4));
}

/* ---- opened boxes (not spawned again from a stale record for RB_DONE_TTL) */
static __inline void rb_done_add(RbState *s, const RbKey *k, uint32_t now)
{
    int i, f = -1;
    for (i = 0; i < RB_DONE_MAX; i++)
        if (s->done[i].used && rb_key_same(&s->done[i].k, k)) { s->done[i].at = now; return; }
    for (i = 0; i < RB_DONE_MAX && f < 0; i++) if (!s->done[i].used) f = i;
    if (f < 0)   /* full: the oldest goes */
        for (f = 0, i = 1; i < RB_DONE_MAX; i++)
            if ((uint32_t)(now - s->done[i].at) > (uint32_t)(now - s->done[f].at)) f = i;
    s->done[f].used = 1;
    s->done[f].k = *k;
    s->done[f].at = now;
}
static __inline int rb_done_has(RbState *s, const RbKey *k, uint32_t now)
{
    int i;
    for (i = 0; i < RB_DONE_MAX; i++) {
        if (s->done[i].used && (int32_t)(now - s->done[i].at) > RB_DONE_TTL) s->done[i].used = 0;
        if (s->done[i].used && rb_key_same(&s->done[i].k, k)) return 1;
    }
    return 0;
}

/* once per frame, before rb_box_new: 1 = the record changed in this frame. The first frame after a
 * reset (the world was loading, or nobody else was here) is no change: a box up then came from the record
 * as it was (map entry), not from a scene of this frame */
static __inline int rb_observe(RbState *s, int valid, const RbKey *k)
{
    int changed = s->seen && (s->prevValid != valid || (valid && !rb_key_same(&s->prev, k)));
    s->stable = (changed || !s->seen) ? 0 : s->stable + 1;
    s->seen = 1;
    s->prevValid = valid;
    if (valid) s->prev = *k; else memset(&s->prev, 0, sizeof s->prev);
    return changed;
}

/* this PC's active box is a new one. copy = chests.c spawned it from the record; changed = what
 * rb_observe said this frame; own = the key from the box itself (room, its x/y, its slot 0) for a box the
 * record does not describe (a maze room's: the game does not record those) */
static __inline void rb_box_new(RbState *s, int copy, int changed, int valid, const RbKey *rec, uint16_t myRoom, const RbKey *own)
{
    int recHere = valid && rec->room == myRoom && !rb_maze(myRoom);
    s->kind = (copy || (!changed && recHere)) ? RB_WORLD : RB_OWN;
    s->key = recHere ? *rec : *own;
}
static __inline void rb_box_gone(RbState *s) { s->kind = RB_NONE; }

/* what to do with this PC's box given the record (the box's first item follows the record's) */
static __inline int rb_box_action(RbState *s, int valid, const RbKey *rec)
{
    if (s->kind != RB_NONE && valid && rb_key_eq(rec, &s->key)) s->key.item = rec->item;
    if (s->kind != RB_WORLD) return RBA_NONE;
    if (!valid) return RBA_REMOVE;
    if (!rb_key_eq(rec, &s->key)) return RBA_DROP;
    return RBA_REFRESH;
}

/* a copy of the record's box may spawn here now */
static __inline int rb_may_spawn(RbState *s, int valid, const RbKey *rec, uint16_t myRoom, int haveBox, int fieldOk, uint32_t now)
{
    return valid && rec->room == myRoom && !rb_maze(myRoom) && !haveBox && fieldOk
        && s->stable >= RB_STABLE && !rb_done_has(s, rec, now);
}

/* this PC's player opens its box: RBO_SHARED = the world's box (a guest asks the host first; the game may
 * clear the record), RBO_DETACHED = a box only this PC has (no claim; the record is another box's and must
 * not be cleared), RBO_GONE = a copy whose box was opened or replaced elsewhere (removed instead) */
static __inline int rb_open_mode(const RbState *s, int valid, const RbKey *rec)
{
    int same = valid && rb_key_eq(rec, &s->key);
    if (s->kind == RB_WORLD) return same ? RBO_SHARED : RBO_GONE;
    return same ? RBO_SHARED : RBO_DETACHED;
}

/* an "opened" message for key k: 1 = this PC's box is that box (remove it) */
static __inline int rb_opened_is_mine(const RbState *s, const RbKey *k)
{
    return s->kind != RB_NONE && rb_key_eq(&s->key, k);
}
