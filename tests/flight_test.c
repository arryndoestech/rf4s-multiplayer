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

    /* a flight: positions, velocity, extrapolation */
    memset(&w, 0, sizeof w);
    r = rec(5, 0x0800 | 100, 1000, 2000, -50, 0);
    i = fl_on_pos(&w, 2, &r, 10);
    CHECK(i >= 0 && w.v[i].state == FLV_FLYING && w.v[i].actor == NULL && w.v[i].from == 2 && w.v[i].fid == 5);
    r = rec(5, 0x0800 | 100, 1300, 2100, -80, 0);
    CHECK(fl_on_pos(&w, 2, &r, 11) == i);
    CHECK(w.v[i].v[0] == 300 && w.v[i].v[1] == 100 && w.v[i].v[2] == -30);
    fl_pos_at(&w.v[i], 11, q);
    CHECK(q[0] == 1300 && q[1] == 2100 && q[2] == -80 && q[3] == 7);
    fl_pos_at(&w.v[i], 13, q);                                   /* two ticks late: carried on */
    CHECK(q[0] == 1900 && q[1] == 2300);
    fl_pos_at(&w.v[i], 11 + FL_EXTRAP + 20, q);                  /* capped */
    CHECK(q[0] == 1300 + 300 * FL_EXTRAP);
    r = rec(5, 0x0800 | 100, 1900, 2300, -60, 0);                /* a gap of two ticks: per-tick step */
    fl_on_pos(&w, 2, &r, 13);
    CHECK(w.v[i].v[0] == 300 && w.v[i].v[2] == 10);
    CHECK(fl_find(&w, 3, 5) < 0 && fl_find(&w, 2, 6) < 0);        /* keyed by thrower and flight id */

    /* landing: held, a late position is ignored, the copy replaces it */
    r = rec(5, 0x0800 | 100, 8 << 12, 9 << 12, 0, 0);
    CHECK(fl_on_end(&w, 2, &r, 20) == i && w.v[i].state == FLV_LANDED && w.v[i].p[0] == (8 << 12));
    fl_pos_at(&w.v[i], 25, q);
    CHECK(q[0] == (8 << 12) && q[1] == (9 << 12));               /* landed: no extrapolation */
    r = rec(5, 0x0800 | 100, 1, 1, 0, 0);
    CHECK(fl_on_pos(&w, 2, &r, 21) == -1 && w.v[i].p[0] == (8 << 12));   /* late unreliable position */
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
