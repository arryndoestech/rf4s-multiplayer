/* fz_flight - flight_logic.h's watcher, fed M_FLIGHT records as grounditems.c hands them over: the input
 * is a stream of [u8 op][u8 from][u8 dt][FlightRec 24 B]; op % 4: a position (fl_on_pos), an end
 * (fl_on_end), a ground copy appearing (fl_on_copy), a tick (fl_tick + fl_pos_at of every visual).
 * Checked: indexes in range, a visual's state one of FLV_*. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fuzz.h"
#include "../../src/flight_logic.h"

const char *fuzz_name(void) { return "flight"; }

void fuzz_init(void)
{
    uint8_t b[27 * 4];
    FlightRec r;
    int k;
    memset(&r, 0, sizeof r);
    for (k = 0; k < 4; k++) {
        b[27 * k] = (uint8_t)(k == 3 ? 1 : k == 2 ? 3 : 0); b[27 * k + 1] = 1; b[27 * k + 2] = 2;
        r.fid = 7; r.word = 0x812; r.x = 1000 * k; r.y = 4096; r.z = -50;
        memcpy(b + 27 * k + 3, &r, sizeof r);
    }
    fuzz_seed(b, sizeof b);
    fuzz_set_max(27 * 64);
}

void fuzz_one(const uint8_t *data, size_t n)
{
    static FlWatch w;
    FuzzIn in = { data, n, 0 };
    uint32_t now = 100;
    int i;
    memset(&w, 0, sizeof w);
    while (fz_left(&in) >= 3 + sizeof(FlightRec)) {
        int op = (int)fz_u8(&in) % 4, from = (int)fz_u8(&in), r;
        FlightRec rec;
        size_t got;
        now += fz_u8(&in);
        memcpy(&rec, fz_take(&in, sizeof rec, &got), sizeof rec);
        r = op == 0 ? fl_on_pos(&w, from, &rec, now) : op == 1 ? fl_on_end(&w, from, &rec, now)
          : op == 2 ? fl_on_copy(&w, from, rec.word, rec.x, rec.y) : fl_tick(&w, now);
        if (r < -1 || r > FL_VIS_MAX) fuzz_fail("op %d returned %d", op, r);
        for (i = 0; i < FL_VIS_MAX; i++) {
            int32_t pos[4];
            if (w.v[i].state > FLV_DEAD) fuzz_fail("visual %d in state %d", i, w.v[i].state);
            fl_pos_at(&w.v[i], now, pos);
            if (w.v[i].state == FLV_DEAD) w.v[i].state = FLV_FREE;   /* the game layer frees it */
        }
        if (w.endedPos < 0 || w.endedPos >= FL_ENDED_RING) fuzz_fail("ended ring position %d", w.endedPos);
    }
}
