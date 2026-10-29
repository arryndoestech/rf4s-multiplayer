/* Standalone test of the items-in-flight rules (src/flight_logic.h; grounditems.c, DESIGN.md section 5
 * "Items in flight"). Build + run: tests\build_tests.bat */
#include <stdio.h>
#include <string.h>
#include "../src/flight_logic.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static FlightRec rec(uint16_t fid, uint16_t word, int32_t x, int32_t y, int32_t z, uint8_t gone)
{
    FlightRec r;
    memset(&r, 0, sizeof r);
    r.fid = fid; r.word = word; r.x = x; r.y = y; r.z = z; r.depth = 7; r.gone = gone;
    return r;
}

int main(void)
{
    static FlWatch w;
    FlightRec r;
    int32_t q[4];
    int i, j, k;
    uint32_t t;

    /* wire sizes */
    CHECK(sizeof(MsgFlightHdr) == 12 && sizeof(FlightRec) == 24);
    CHECK(sizeof(MsgFlightHdr) + FL_MAX * sizeof(FlightRec) == 204);

    /* thrower */
    CHECK(fl_sender_step(1, 1, 0) == FLS_POS);
    CHECK(fl_sender_step(1, 1, FL_TTL) == FLS_POS);
    CHECK(fl_sender_step(1, 1, FL_TTL + 1) == FLS_END_LANDED);   /* never lands: reported landed */
    CHECK(fl_sender_step(1, 0, 3) == FLS_END_LANDED);            /* resting tick (or caught) */
    CHECK(fl_sender_step(0, 0, 3) == FLS_END_GONE);              /* destroyed: used up, water */
    CHECK(fl_sender_step(0, 1, 3) == FLS_END_GONE);

    /* map exits (mapjthrow): where an item of this PC lies, and the legs of its flight */
    {
        uint32_t pl = 77;
        FlLeg g, was;
        int more;
        CHECK(fl_maze_room(442) && fl_maze_room(453) && !fl_maze_room(441) && !fl_maze_room(454) && !fl_maze_room(0));
        CHECK(fl_item_place(12, 12, 0, &pl) && pl == 0);                 /* this PC's room: its place */
        CHECK(fl_item_place(445, 445, 0x1234500u, &pl) && pl == 0x1234500u);   /* maze, this cell */
        CHECK(fl_item_place(13, 12, 0, &pl) && pl == 0);                 /* another room outside the maze: place 0 */
        CHECK(fl_item_place(13, 445, 0x1234500u, &pl) && pl == 0);       /* thrower in the maze, item outside */
        pl = 9;
        CHECK(!fl_item_place(446, 12, 0, &pl) && pl == 9);               /* another maze room: unknown */

        g.fid = 4; g.room = 12; g.place = 0; g.since = 100;
        CHECK(fl_leg_step(&g, &was, 1, 1, 105, 12, 12, 0, 5, &more) == FLS_POS && more && g.fid == 4 && was.fid == 4);
        /* the thrower left (its own room is 30 now): the item flies on in room 12 */
        CHECK(fl_leg_step(&g, &was, 1, 1, 106, 12, 30, 0, 5, &more) == FLS_POS && more && g.room == 12);
        /* an exit moved it to room 13: the leg in 12 ends as gone, a new leg in 13 follows it */
        CHECK(fl_leg_step(&g, &was, 1, 1, 107, 13, 12, 0, 6, &more) == FLS_END_GONE && more);
        CHECK(was.fid == 4 && was.room == 12 && g.fid == 6 && g.room == 13 && g.place == 0 && g.since == 107);
        CHECK(fl_leg_step(&g, &was, 1, 1, 110, 13, 12, 0, 6, &more) == FLS_POS && more && was.room == 13);
        CHECK(fl_leg_step(&g, &was, 1, 0, 111, 13, 12, 0, 6, &more) == FLS_END_LANDED && !more && was.fid == 6);
        /* the new leg's TTL counts from the move */
        g.fid = 6; g.room = 13; g.place = 0; g.since = 107;
        CHECK(fl_leg_step(&g, &was, 1, 1, 107 + FL_TTL, 13, 12, 0, 6, &more) == FLS_POS);
        CHECK(fl_leg_step(&g, &was, 1, 1, 108 + FL_TTL, 13, 12, 0, 6, &more) == FLS_END_LANDED && !more);
        /* moved into a maze room: the leg ends, nothing follows */
        g.fid = 7; g.room = 12; g.place = 0; g.since = 0;
        CHECK(fl_leg_step(&g, &was, 1, 1, 5, 442, 12, 0, 8, &more) == FLS_END_GONE && !more && g.fid == 7 && was.room == 12);
        /* destroyed (a maze exit destroys it; used up, water): gone in its leg's room, whatever the room reads */
        g.fid = 9; g.room = 12; g.place = 0; g.since = 0;
        CHECK(fl_leg_step(&g, &was, 0, 0, 5, 12, 12, 0, 10, &more) == FLS_END_GONE && !more && was.fid == 9);
    }

    /* a flight: buffered samples and the playback clock (one sender tick per local tick, behind the
     * newest sample by the adaptive delay; a steady one-per-tick stream plays back undistorted) */
    memset(&w, 0, sizeof w);
    r = rec(5, 0x0800 | 100, 1000, 2000, -50, 0);
    i = fl_on_pos(&w, 2, &r, 10);
    CHECK(i >= 0 && w.v[i].state == FLV_FLYING && w.v[i].actor == NULL && w.v[i].from == 2 && w.v[i].fid == 5);
    CHECK(w.v[i].ringN == 1 && w.v[i].ringAt[0] == 10 && w.v[i].ringP[0][0] == 1000);
    fl_render(&w.v[i], q);
    CHECK(q[0] == 1000 && q[1] == 2000 && q[2] == -50 && q[3] == 7);   /* the clock is before the first sample: hold it */
    for (t = 11; t < 40; t++) {
        r = rec(5, 0x0800 | 100, 1000 + (int32_t)(t - 10) * 100, 2000, -50, 0);
        CHECK(fl_on_pos(&w, 2, &r, t) == i);
        fl_render(&w.v[i], q);
        CHECK(q[0] == 1000 + (t > 14 ? (int32_t)(t - 14) : 0) * 100);   /* FL_DELAY_START behind the newest, undistorted */
    }
    /* a late sample (a two-tick gap) does not jump the drawn position: it plays on between the buffered ones */
    {
        int32_t xBefore;
        fl_render(&w.v[i], q);
        xBefore = q[0];
        r = rec(5, 0x0800 | 100, 1000 + (int32_t)(t - 10 + 2) * 100, 2000, -50, 0);   /* two ticks late */
        fl_on_pos(&w, 2, &r, t + 2);
        fl_render(&w.v[i], q);
        CHECK(q[0] <= 1000 + (int32_t)(t - 10 + 2) * 100 && q[0] >= xBefore);   /* never past the newest, never back */
        CHECK(fl_find(&w, 3, 5) < 0 && fl_find(&w, 2, 6) < 0);                 /* keyed by thrower and flight id */
    }
    /* two samples in one tick: the later replaces the earlier (one buffered position per tick) */
    memset(&w, 0, sizeof w);
    r = rec(6, 0x0800 | 100, 100, 0, 0, 0);
    i = fl_on_pos(&w, 2, &r, 50);
    r = rec(6, 0x0800 | 100, 200, 0, 0, 0);
    CHECK(fl_on_pos(&w, 2, &r, 50) == i && w.v[i].ringN == 1 && w.v[i].ringP[0][0] == 200);
    /* the ring keeps at most FL_RING samples; the oldest falls out, the drawn position stays within the stream */
    for (t = 51; t < 50 + FL_RING + 40; t++) {
        r = rec(6, 0x0800 | 100, 200 + (int32_t)(t - 50) * 10, 0, 0, 0);
        fl_on_pos(&w, 2, &r, t);
        fl_render(&w.v[i], q);
        CHECK(w.v[i].ringN <= FL_RING && q[0] >= 200 && q[0] <= 200 + (int32_t)(t - 50) * 10);
    }

    /* landing: held at the spot, a late position is ignored, the copy replaces it (the flight of fid 6 above) */
    r = rec(6, 0x0800 | 100, 8 << 12, 9 << 12, 0, 0);
    CHECK(fl_on_end(&w, 2, &r, t) == i && w.v[i].state == FLV_LANDED && w.v[i].p[0] == (8 << 12));
    fl_render(&w.v[i], q);
    CHECK(q[0] == (8 << 12) && q[1] == (9 << 12) && q[2] == 0 && q[3] == 7);   /* landed: the rest spot */
    r = rec(6, 0x0800 | 100, 1, 1, 0, 0);
    CHECK(fl_on_pos(&w, 2, &r, t + 1) == -1 && w.v[i].p[0] == (8 << 12));   /* late unreliable position */
    CHECK(fl_on_copy(&w, 1, 100, 8 << 12, 9 << 12) < 0);          /* another owner's copy */
    CHECK(fl_on_copy(&w, 2, 101, 8 << 12, 9 << 12) < 0);          /* another item */
    CHECK(fl_on_copy(&w, 2, 100, 40 << 12, 9 << 12) < 0);         /* too far */
    CHECK(fl_on_copy(&w, 2, 0x1000 | 100, (8 << 12) + 4096, 9 << 12) == i && w.v[i].state == FLV_DEAD);   /* count bits ignored */
    w.v[i].state = FLV_FREE;

    /* the hold runs out without a copy; a stale flight goes */
    memset(&w, 0, sizeof w);
    r = rec(1, 0x0800 | 7, 0, 0, 0, 0);
    i = fl_on_pos(&w, 1, &r, 100);
    r = rec(2, 0x0800 | 7, 0, 0, 0, 0);
    j = fl_on_pos(&w, 1, &r, 100);
    CHECK(i >= 0 && j >= 0 && i != j);
    r = rec(1, 0x0800 | 7, 5, 5, 0, 0);
    fl_on_end(&w, 1, &r, 101);
    fl_tick(&w, 101 + FL_HOLD);
    CHECK(w.v[i].state == FLV_LANDED);                           /* held */
    CHECK(w.v[j].state == FLV_DEAD);                             /* no news for FL_STALE ticks */
    CHECK(fl_tick(&w, 102 + FL_HOLD) >= 1 && w.v[i].state == FLV_DEAD && w.v[j].state == FLV_DEAD);
    memset(&w, 0, sizeof w);
    r = rec(3, 0x0800 | 7, 0, 0, 0, 0);
    i = fl_on_pos(&w, 1, &r, 0xFFFFFFF0u);                       /* tick wrap */
    CHECK(fl_tick(&w, 5) == 0 && w.v[i].state == FLV_FLYING);
    CHECK(fl_tick(&w, 0xFFFFFFF0u + FL_STALE + 1) == 1);

    /* gone: at once; an end before any position: noted, nothing drawn, its positions ignored */
    memset(&w, 0, sizeof w);
    r = rec(9, 0x0800 | 7, 0, 0, 0, 0);
    i = fl_on_pos(&w, 0, &r, 1);
    r.gone = 1;
    CHECK(fl_on_end(&w, 0, &r, 2) == i && w.v[i].state == FLV_DEAD);
    r = rec(10, 0x0800 | 7, 0, 0, 0, 0);
    CHECK(fl_on_end(&w, 0, &r, 2) == -1);
    CHECK(fl_on_pos(&w, 0, &r, 3) == -1 && fl_find(&w, 0, 10) < 0);
    CHECK(fl_on_pos(&w, 1, &r, 3) >= 0);                         /* the same id from another thrower is another flight */

    /* full table; the ended ring forgets the oldest */
    memset(&w, 0, sizeof w);
    for (k = 0; k < FL_VIS_MAX; k++) { r = rec((uint16_t)(100 + k), 0x0800 | 7, 0, 0, 0, 0); CHECK(fl_on_pos(&w, 1, &r, 1) >= 0); }
    r = rec(999, 0x0800 | 7, 0, 0, 0, 0);
    CHECK(fl_on_pos(&w, 1, &r, 1) == -1);
    memset(&w, 0, sizeof w);
    for (k = 0; k < FL_ENDED_RING + 1; k++) fl_note_ended(&w, 2, (uint16_t)k);
    CHECK(!fl_was_ended(&w, 2, 0) && fl_was_ended(&w, 2, 1) && fl_was_ended(&w, 2, FL_ENDED_RING));
    fl_note_ended(&w, 2, 5);                                     /* noted twice: one slot */
    CHECK(fl_was_ended(&w, 2, 1));

    if (fails) { printf("flight_test: %d FAILED\n", fails); return 1; }
    printf("flight_test: all passed\n");
    return 0;
}
