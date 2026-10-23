/* fz_lift - lift_logic.h, the liftable objects behind M_CHESTS kinds for lifting and knocked crates: the
 * host's hold table (lf_claim / lf_refresh / lf_release / lf_drop_player / lf_holder), the gone list
 * and the hop records (lf_hop_unpack of 1..20 records, as chests.c reads them from a message).
 * Input: a stream of [u8 op][u8 player][u8 dt][LiftKey 6 B][u16 room][u8 place] or, for op 7,
 * [u8 count] + count x LiftRec. Checked: a hold has one holder, nobody holds after lf_drop_player. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fuzz.h"
#include "../../src/lift_logic.h"

const char *fuzz_name(void) { return "lift"; }

void fuzz_init(void)
{
    uint8_t b[64];
    LiftRec c[1 + LF_HOP_N];
    LiftKey k = { 53, 10, -4 };
    int32_t v[LF_HOP_N];
    int i, n;
    memset(b, 0, sizeof b);
    for (i = 0; i < 4; i++) { b[12 * i] = (uint8_t)i; b[12 * i + 1] = 1; b[12 * i + 2] = 10; memcpy(b + 12 * i + 3, &k, 6); b[12 * i + 9] = 7; }
    fuzz_seed(b, 48);
    for (i = 0; i < LF_HOP_N; i++) v[i] = i * 0x10001;
    n = lf_hop_pack(c, &k, v);
    b[0] = 7; b[1] = (uint8_t)n;
    fuzz_seed(b, 2);
    {
        static uint8_t h[2 + sizeof c];
        h[0] = 7; h[1] = (uint8_t)n;
        memcpy(h + 2, c, sizeof c);
        fuzz_seed(h, sizeof h);
    }
    fuzz_set_max(2048);
}

void fuzz_one(const uint8_t *data, size_t n)
{
    static LiftHold t[LF_HOLDS];
    static LiftGone g;
    FuzzIn in = { data, n, 0 };
    uint32_t now = 1000;
    int i;
    memset(t, 0, sizeof t);
    memset(&g, 0, sizeof g);
    while (fz_left(&in) >= 2) {
        int op = (int)fz_u8(&in) % 8;
        if (op == 7) {
            LiftRec c[20];
            LiftKey k;
            int32_t v[LF_HOP_N];
            size_t cnt = fz_u8(&in) % 21, got;
            if (cnt * sizeof(LiftRec) > fz_left(&in)) cnt = fz_left(&in) / sizeof(LiftRec);
            const uint8_t *src = fz_take(&in, cnt * sizeof(LiftRec), &got);
            memcpy(c, src, got);
            lf_hop_unpack(c, (int)cnt, &k, v);
            continue;
        }
        {
            int p = (int)(fz_u8(&in) % 4), r;
            LiftKey k;
            uint16_t room;
            uint32_t place;
            now += fz_u8(&in) * 50;
            k.chr = (uint16_t)fz_u16(&in); k.sx = (int16_t)fz_u16(&in); k.sy = (int16_t)fz_u16(&in);
            room = (uint16_t)fz_u16(&in);
            place = fz_u8(&in);
            switch (op) {
            case 0: r = lf_claim(t, room, place, &k, p, now); if (r == 1 && lf_holder(t, room, place, &k, now) != p) fuzz_fail("claimed but not the holder"); break;
            case 1: lf_refresh(t, room, place, &k, p, now); break;
            case 2: lf_release(t, room, place, &k, p); break;
            case 3:
                lf_drop_player(t, p);
                for (i = 0; i < LF_HOLDS; i++) if (t[i].used && t[i].holder == p) fuzz_fail("player %d still holds after leaving", p);
                break;
            case 4: lf_gone_place(&g, room, place); break;
            case 5: lf_gone_add(&g, room, place, &k); if (g.n < 0 || g.n > LF_GONE_MAX) fuzz_fail("gone list of %d", g.n); break;
            case 6: lf_gone_has(&g, room, place, &k); lf_hop_holds((int)now, (int)(now + place)); break;
            }
        }
        for (i = 0; i < LF_HOLDS; i++) {
            int j;
            if (!t[i].used) continue;
            for (j = i + 1; j < LF_HOLDS; j++)
                if (t[j].used && t[j].room == t[i].room && t[j].place == t[i].place && lf_key_eq(&t[i].k, &t[j].k)) fuzz_fail("one object held twice");
        }
    }
}
