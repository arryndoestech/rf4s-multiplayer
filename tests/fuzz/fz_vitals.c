/* fz_vitals - the received status bytes of two small messages: M_VITALS' extension (vitals.h vx_read,
 * then the tags and the food time it feeds the HUD) and M_STATS (stats_logic.h st_unpack, then the
 * cells and lines the F9 panel shows). Input: [u8 which][message]. Seeds: a packed M_VITALS + extension
 * and an st_pack message. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fuzz.h"
#include "proto.h"
#include "../../src/vitals.h"
#include "../../src/stats_logic.h"

const char *fuzz_name(void) { return "vitals"; }

void fuzz_init(void)
{
    uint8_t b[1 + sizeof(MsgVitals) + sizeof(VitalsExt)];
    MsgVitals v;
    VitalsExt x;
    StBook bk;
    MsgStats m;
    uint8_t s[1 + sizeof m];
    memset(&v, 0, sizeof v);
    v.type = M_VITALS; v.hp = 100; v.hp_max = 200;
    vx_fill(&x, VX_POISON | VX_COLD, 0x123, 3600 * 60);
    b[0] = 0;
    memcpy(b + 1, &v, sizeof v);
    memcpy(b + 1 + sizeof v, &x, sizeof x);
    fuzz_seed(b, sizeof b);
    memset(&bk, 0, sizeof bk);
    st_reset(&bk, 1);
    st_add(&bk, ST_DEFEATS, 7);
    st_pack(&bk, 70, &m);
    s[0] = 1;
    memcpy(s + 1, &m, sizeof m);
    fuzz_seed(s, sizeof s);
    fuzz_set_max(512);
}

void fuzz_one(const uint8_t *data, size_t n)
{
    char t[64], cell[64], lines[4096];
    if (n < 1) return;
    if (!(data[0] & 1)) {
        VitalsExt x;
        int base = (int)sizeof(MsgVitals);
        if (vx_read(data + 1, (int)n - 1, base, &x)) {
            if (x.ailments & ~VX_AILMENTS || x.food_item & ~0x7FF) fuzz_fail("vx_read let bits through");
            vx_tags(x.ailments, t, sizeof t);
            vx_tags(x.ailments, t, 5);
            vx_food_time(x.food_left, t, sizeof t);
        }
        vx_read(data + 1, (int)n - 1, (int)(n / 2), &x);
    } else {
        static StBook b;
        int from, k, i;
        st_reset(&b, 0);
        from = st_unpack(&b, data + 1, (int)n - 1, (data[0] >> 1) % 6 - 1);
        if (from >= ST_PLAYERS || from == 0) fuzz_fail("st_unpack stored for player %d", from);
        for (i = 0; i < ST_PLAYERS; i++) {
            st_header(&b, i, cell, sizeof cell);
            for (k = 0; k < ST_N; k++) st_cell(&b, i, k, cell, sizeof cell);
        }
        st_format_lines(&b, lines, sizeof lines);
        st_format_lines(&b, lines, 40);
    }
}
