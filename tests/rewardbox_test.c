/* Standalone test of the shared reward box rules (src/rewardbox_logic.h; build: tests\build_tests.bat). */
#include <stdio.h>
#include <string.h>
#include "../src/rewardbox_logic.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

/* a record as RewardPopup_SpawnAndMarkItemsDiscovered writes it */
static void make_rec(uint8_t *rec, uint16_t room, uint16_t x, uint16_t y, uint16_t item0, uint8_t level0, uint16_t item1)
{
    memset(rec, 0, RB_REC_SIZE);
    memcpy(rec, &item0, 2);
    rec[4] = level0;
    memcpy(rec + RB_SLOT_STRIDE, &item1, 2);
    memcpy(rec + RB_REC_ROOM, &room, 2);
    memcpy(rec + RB_REC_X, &x, 2);
    memcpy(rec + RB_REC_Y, &y, 2);
}

/* one frame on a PC: observe the record; returns `changed` */
static int frame(RbState *s, const uint8_t *rec, RbKey *k, int *valid)
{
    *valid = rb_key_of_record(rec, k);
    return rb_observe(s, *valid, k);
}

int main(void)
{
    uint8_t rec[RB_REC_SIZE], empty[RB_REC_SIZE], other[RB_REC_SIZE];
    RbState owner, viewer;
    RbKey k, none, own = { 300, 10, 20, 5 };
    int valid, changed, i;
    uint32_t now = 1000;

    memset(&owner, 0, sizeof owner);
    memset(&viewer, 0, sizeof viewer);
    memset(empty, 0, sizeof empty);
    memset(&none, 0, sizeof none);
    /* 3 cabbages (item 0x2A, qty 3) at level 2, and a second item */
    make_rec(rec, 300, 210, 122, (uint16_t)(0x2A | (3 << 11)), 2, 0x101);
    make_rec(other, 301, 40, 50, 0x77, 0, 0);

    /* the record's key and slots */
    CHECK(rb_key_of_record(rec, &k) == 1);
    CHECK(k.room == 300 && k.x == 210 && k.y == 122 && k.item == (0x2A | (3 << 11)));
    CHECK(rb_slot_item(rec, 0) == 0x2A && rb_slot_byte(rec, 0) == (2 | (3 << 4)));
    CHECK(rb_slot_item(rec, 1) == 0x101 && rb_slot_item(rec, 2) == 0);
    CHECK(rb_key_of_record(empty, &k) == 0);
    CHECK(rb_maze(442) && rb_maze(453) && !rb_maze(441) && !rb_maze(454) && !rb_maze(300));

    /* the owner: empty record for a while, then its scene spawns the box and writes the record in one frame */
    for (i = 0; i < 20; i++) frame(&owner, empty, &k, &valid);
    changed = frame(&owner, rec, &k, &valid);
    CHECK(changed == 1);
    rb_box_new(&owner, 0, changed, valid, &k, 300, &own);
    CHECK(owner.kind == RB_OWN && rb_key_eq(&owner.key, &k));
    CHECK(rb_box_action(&owner, valid, &k) == RBA_NONE);
    CHECK(rb_open_mode(&owner, valid, &k) == RBO_SHARED);
    /* its record is overwritten (another box) or cleared by a concurrent write: the own box stays */
    frame(&owner, other, &k, &valid);
    CHECK(rb_box_action(&owner, valid, &k) == RBA_NONE);
    CHECK(rb_open_mode(&owner, valid, &k) == RBO_DETACHED);
    frame(&owner, empty, &k, &valid);
    CHECK(rb_box_action(&owner, valid, &k) == RBA_NONE);
    CHECK(rb_open_mode(&owner, valid, &k) == RBO_DETACHED);
    /* only an "opened" message with its key removes it */
    rb_key_of_record(rec, &k);
    CHECK(rb_opened_is_mine(&owner, &k));
    rb_key_of_record(other, &k);
    CHECK(!rb_opened_is_mine(&owner, &k));

    /* a viewer in the same room: the record arrives; a copy only once it has been steady */
    for (i = 0; i < 5; i++) frame(&viewer, empty, &k, &valid);
    CHECK(!rb_may_spawn(&viewer, valid, &k, 300, 0, 1, now));
    changed = frame(&viewer, rec, &k, &valid);
    CHECK(changed && !rb_may_spawn(&viewer, valid, &k, 300, 0, 1, now));
    for (i = 0; i < RB_STABLE - 1; i++) { frame(&viewer, rec, &k, &valid); CHECK(!rb_may_spawn(&viewer, valid, &k, 300, 0, 1, now)); }
    frame(&viewer, rec, &k, &valid);
    CHECK(rb_may_spawn(&viewer, valid, &k, 300, 0, 1, now));
    CHECK(!rb_may_spawn(&viewer, valid, &k, 301, 0, 1, now));   /* another room */
    CHECK(!rb_may_spawn(&viewer, valid, &k, 300, 1, 1, now));   /* a box is up here already */
    CHECK(!rb_may_spawn(&viewer, valid, &k, 300, 0, 0, now));   /* scene, menu or transition */
    rb_box_new(&viewer, 1, 0, valid, &k, 300, &k);
    CHECK(viewer.kind == RB_WORLD && rb_key_eq(&viewer.key, &k));
    CHECK(rb_box_action(&viewer, valid, &k) == RBA_REFRESH);
    CHECK(rb_open_mode(&viewer, valid, &k) == RBO_SHARED);
    /* op 460 changes its first item on the owner's PC: still the same box, refreshed */
    make_rec(rec, 300, 210, 122, 0x55, 1, 0x101);
    changed = frame(&viewer, rec, &k, &valid);
    CHECK(changed && rb_box_action(&viewer, valid, &k) == RBA_REFRESH && viewer.key.item == 0x55);
    CHECK(rb_open_mode(&viewer, valid, &k) == RBO_SHARED);
    CHECK(rb_box_action(&owner, valid, &k) == RBA_NONE && owner.key.item == 0x55);
    CHECK(rb_open_mode(&owner, valid, &k) == RBO_SHARED);
    /* the owner opens it: the record is cleared, the copy goes with the puff */
    frame(&viewer, empty, &k, &valid);
    CHECK(rb_box_action(&viewer, valid, &k) == RBA_REMOVE);
    CHECK(rb_open_mode(&viewer, valid, &k) == RBO_GONE);
    /* ... or another box replaced it: dropped silently */
    frame(&viewer, other, &k, &valid);
    CHECK(rb_box_action(&viewer, valid, &k) == RBA_DROP);
    CHECK(rb_open_mode(&viewer, valid, &k) == RBO_GONE);
    rb_box_gone(&viewer);
    CHECK(rb_box_action(&viewer, valid, &k) == RBA_NONE);
    CHECK(!rb_opened_is_mine(&viewer, &k));

    /* the game respawns the box at map entry from a record that was already there: a world copy */
    memset(&viewer, 0, sizeof viewer);
    for (i = 0; i < 3; i++) changed = frame(&viewer, rec, &k, &valid);
    CHECK(!changed);
    rb_box_new(&viewer, 0, changed, valid, &k, 300, &own);
    CHECK(viewer.kind == RB_WORLD);
    /* the first frame after a reset is no change: a box up then is the record's (a join, a load) */
    memset(&viewer, 0, sizeof viewer);
    changed = frame(&viewer, rec, &k, &valid);
    CHECK(!changed && viewer.stable == 0);
    rb_box_new(&viewer, 0, changed, valid, &k, 300, &own);
    CHECK(viewer.kind == RB_WORLD);
    /* a box whose record is in another room (or none): the box's own key */
    memset(&viewer, 0, sizeof viewer);
    changed = frame(&viewer, other, &k, &valid);
    rb_box_new(&viewer, 0, changed, valid, &k, 300, &own);
    CHECK(viewer.kind == RB_OWN && rb_key_eq(&viewer.key, &own));

    /* maze rooms: the game records nothing there; never a copy, a box there is its PC's own */
    memset(&viewer, 0, sizeof viewer);
    make_rec(other, 445, 40, 50, 0x77, 0, 0);
    for (i = 0; i < 30; i++) frame(&viewer, other, &k, &valid);
    CHECK(!rb_may_spawn(&viewer, valid, &k, 445, 0, 1, now));
    rb_box_new(&viewer, 0, 0, valid, &k, 445, &own);
    CHECK(viewer.kind == RB_OWN && rb_key_eq(&viewer.key, &own));

    /* an opened box is not spawned again from a stale record, until the list forgets it */
    memset(&viewer, 0, sizeof viewer);
    for (i = 0; i < 30; i++) frame(&viewer, rec, &k, &valid);
    rb_done_add(&viewer, &k, now);
    CHECK(rb_done_has(&viewer, &k, now + 10));
    { RbKey next = k; next.item = 0x99;   /* the next box a later request puts on the same spot */
      CHECK(!rb_done_has(&viewer, &next, now + 10)); }
    CHECK(!rb_may_spawn(&viewer, valid, &k, 300, 0, 1, now + 10));
    CHECK(rb_may_spawn(&viewer, valid, &k, 300, 0, 1, now + RB_DONE_TTL + 1));
    CHECK(!rb_done_has(&viewer, &k, now + RB_DONE_TTL + 2));
    /* the list keeps the newest RB_DONE_MAX keys */
    memset(&viewer, 0, sizeof viewer);
    for (i = 0; i < RB_DONE_MAX + 2; i++) { RbKey d = { 300, (uint16_t)i, 1, 9 }; rb_done_add(&viewer, &d, now + (uint32_t)i); }
    { RbKey d0 = { 300, 0, 1, 9 }, d1 = { 300, 1, 1, 9 }, dl = { 300, RB_DONE_MAX + 1, 1, 9 }, d2 = { 300, 2, 1, 9 };
      CHECK(!rb_done_has(&viewer, &d0, now + 20));
      CHECK(!rb_done_has(&viewer, &d1, now + 20));
      CHECK(rb_done_has(&viewer, &d2, now + 20));
      CHECK(rb_done_has(&viewer, &dl, now + 20)); }
    /* adding a key again refreshes it, no second entry */
    memset(&viewer, 0, sizeof viewer);
    rb_key_of_record(rec, &k);
    rb_done_add(&viewer, &k, now);
    rb_done_add(&viewer, &k, now + RB_DONE_TTL - 10);
    CHECK(rb_done_has(&viewer, &k, now + RB_DONE_TTL + 100));
    for (i = 1; i < RB_DONE_MAX; i++) CHECK(!viewer.done[i].used);
    (void)none;

    if (fails) { printf("rewardbox_test: %d FAILED\n", fails); return 1; }
    printf("rewardbox_test: all passed\n");
    return 0;
}
