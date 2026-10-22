/* Standalone test of the liftable map object rules (src/lift_logic.h; build: tests\build_tests.bat). */
#include <stdio.h>
#include <string.h>
#include "../src/lift_logic.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

int main(void)
{
    LiftHold t[LF_HOLDS];
    LiftGone g;
    LiftKey crate = { 143, 210, 122 }, f9crate = { 143, 242, 122 }, chair = { 1066, 344, 336 };
    uint32_t now = 1000;
    int i;

    memset(t, 0, sizeof t);
    memset(&g, 0, sizeof g);

    /* first claim wins; the holder may claim again; others are refused */
    CHECK(lf_holder(t, 300, 0, &crate, now) == -1);
    CHECK(lf_claim(t, 300, 0, &crate, 1, now) == 1);
    CHECK(lf_claim(t, 300, 0, &crate, 2, now + 10) == 0);
    CHECK(lf_claim(t, 300, 0, &crate, 0, now + 10) == 0);
    CHECK(lf_claim(t, 300, 0, &crate, 1, now + 20) == 1);
    CHECK(lf_holder(t, 300, 0, &crate, now + 20) == 1);
    /* the same key in another room or place is another object */
    CHECK(lf_claim(t, 301, 0, &crate, 2, now) == 1);
    CHECK(lf_claim(t, 300, 7, &crate, 2, now) == 1);
    CHECK(lf_claim(t, 300, 0, &f9crate, 2, now) == 1);

    /* only the holder releases */
    CHECK(!lf_release(t, 300, 0, &crate, 2));
    CHECK(lf_holder(t, 300, 0, &crate, now + 30) == 1);
    CHECK(lf_release(t, 300, 0, &crate, 1));
    CHECK(lf_holder(t, 300, 0, &crate, now + 30) == -1);
    CHECK(lf_claim(t, 300, 0, &crate, 2, now + 40) == 1);

    /* refreshes keep a hold alive; one nobody refreshes is freed */
    now = 10000;
    memset(t, 0, sizeof t);
    CHECK(lf_claim(t, 300, 0, &chair, 3, now) == 1);
    for (i = 1; i <= 10; i++) CHECK(lf_refresh(t, 300, 0, &chair, 3, now + i * LF_REFRESH));
    CHECK(lf_holder(t, 300, 0, &chair, now + 10 * LF_REFRESH + LF_HOLD_TTL) == 3);
    CHECK(lf_holder(t, 300, 0, &chair, now + 10 * LF_REFRESH + LF_HOLD_TTL + 1) == -1);
    /* an unused grant is freed the same way */
    CHECK(lf_claim(t, 300, 0, &crate, 2, now) == 1);
    CHECK(lf_claim(t, 300, 0, &crate, 1, now + LF_HOLD_TTL) == 0);
    CHECK(lf_claim(t, 300, 0, &crate, 1, now + LF_HOLD_TTL + 1) == 1);

    /* a refresh from a second lifter does not steal the hold (both lifted within one round trip) */
    memset(t, 0, sizeof t);
    CHECK(lf_claim(t, 300, 0, &crate, 0, now) == 1);
    CHECK(!lf_refresh(t, 300, 0, &crate, 2, now + 5));
    CHECK(lf_holder(t, 300, 0, &crate, now + 5) == 0);
    /* a lift the host did not decide (refresh of a free object) takes it */
    CHECK(lf_refresh(t, 300, 0, &f9crate, 2, now + 5));
    CHECK(lf_holder(t, 300, 0, &f9crate, now + 5) == 2);

    /* a player who leaves frees everything it held */
    CHECK(lf_claim(t, 301, 0, &chair, 2, now + 6) == 1);
    CHECK(lf_drop_player(t, 2) == 2);
    CHECK(lf_holder(t, 300, 0, &f9crate, now + 7) == -1 && lf_holder(t, 301, 0, &chair, now + 7) == -1);
    CHECK(lf_holder(t, 300, 0, &crate, now + 7) == 0);

    /* a full table refuses (nothing is lifted twice) */
    memset(t, 0, sizeof t);
    for (i = 0; i < LF_HOLDS; i++) { LiftKey k = { 143, (int16_t)i, 0 }; CHECK(lf_claim(t, 300, 0, &k, 1, now) == 1); }
    CHECK(lf_claim(t, 300, 0, &chair, 2, now) == -1);
    CHECK(lf_claim(t, 300, 0, &chair, 2, now + LF_HOLD_TTL + 1) == 1);   /* after the old holds expired */

    /* the gone list belongs to one place; a new place starts empty */
    lf_gone_place(&g, 300, 0);
    CHECK(lf_gone_add(&g, 300, 0, &crate));
    CHECK(!lf_gone_add(&g, 300, 0, &crate));
    CHECK(!lf_gone_add(&g, 301, 0, &f9crate));          /* another place: not this PC's */
    CHECK(lf_gone_has(&g, 300, 0, &crate) && !lf_gone_has(&g, 300, 0, &f9crate) && !lf_gone_has(&g, 301, 0, &crate));
    lf_gone_place(&g, 300, 0);                         /* same place: kept */
    CHECK(lf_gone_has(&g, 300, 0, &crate));
    lf_gone_place(&g, 301, 0);
    CHECK(g.n == 0 && !lf_gone_has(&g, 300, 0, &crate));
    lf_gone_place(&g, 300, 0);                         /* back again: the room was spawned anew */
    CHECK(!lf_gone_has(&g, 300, 0, &crate));
    for (i = 0; i < LF_GONE_MAX + 3; i++) { LiftKey k = { 1064, (int16_t)i, 1 }; CHECK(lf_gone_add(&g, 300, 0, &k)); }
    CHECK(g.n == LF_GONE_MAX);
    { LiftKey first = { 1064, 0, 1 }, last = { 1064, LF_GONE_MAX + 2, 1 };
      CHECK(!lf_gone_has(&g, 300, 0, &first) && lf_gone_has(&g, 300, 0, &last)); }

    /* a crate knocked into the air (kind 10): every launch field crosses whole, signs and high halves too */
    { LiftRec c[1 + LF_HOP_N + 2], sw;
      LiftKey k;
      int32_t v[LF_HOP_N], w[LF_HOP_N];
      int n;
      for (i = 0; i < LF_HOP_N; i++) v[i] = (int32_t)(0x12345 * (i + 1)) * (i & 1 ? -1 : 1);
      v[3] = -1; v[6] = -12288; v[8] = 0xC000; v[10] = 655370;
      n = lf_hop_pack(c, &crate, v);
      CHECK(n == 1 + LF_HOP_N && n <= 16);              /* fits one MsgChests (16 records) */
      memset(w, 0, sizeof w);
      CHECK(lf_hop_unpack(c, n, &k, w) && lf_key_eq(&k, &crate) && !memcmp(v, w, sizeof v));
      sw = c[2]; c[2] = c[5]; c[5] = sw;                 /* any order */
      memset(w, 0, sizeof w);
      CHECK(lf_hop_unpack(c, n, &k, w) && !memcmp(v, w, sizeof v));
      CHECK(!lf_hop_unpack(c, n - 1, &k, w));            /* a field missing */
      c[n] = c[1];
      CHECK(!lf_hop_unpack(c, n + 1, &k, w));            /* a field twice */
      c[n].chr = LF_HOP_N;
      CHECK(!lf_hop_unpack(c, n + 1, &k, w));            /* an unknown field */
    }
    /* the copy's own hop keeps it from the flag / gone removal for LF_HOP_HOLD frames */
    CHECK(lf_hop_holds(100, 100) && lf_hop_holds(100, 100 + LF_HOP_HOLD - 1));
    CHECK(!lf_hop_holds(100, 100 + LF_HOP_HOLD) && !lf_hop_holds(100, 99));
    /* the hitter's PC: broken = its flag set (flagged), or seen landed (no flag), in the room of the hit */
    CHECK(lf_hit_broke(760, 1, 0, 1) && !lf_hit_broke(760, 0, 1, 1));
    CHECK(lf_hit_broke(-1, 0, 1, 1) && !lf_hit_broke(-1, 0, 0, 1));
    CHECK(!lf_hit_broke(760, 1, 1, 0) && !lf_hit_broke(-1, 0, 1, 0));

    if (fails) { printf("lift_test: %d FAILED\n", fails); return 1; }
    printf("lift_test: all passed\n");
    return 0;
}
