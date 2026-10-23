/* netsave_test.c - netsave: the link verdict (netstats_logic.h) and the save reminder's day counting
 * (savenag_logic.h). DESIGN.md section 17. */
#include <stdio.h>
#include <string.h>
#include "netstats_logic.h"
#include "savenag_logic.h"

static int s_fail, s_n;
#define CHECK(c) do { s_n++; if (!(c)) { s_fail++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static int verdict(int rtt, int jit, int quiet, int pings, int pongs, int frags, int resends)
{
    NsInput in;
    in.rttMs = rtt; in.jitterMs = jit; in.quietMs = quiet;
    in.pings = (uint64_t)pings; in.pongs = (uint64_t)pongs; in.frags = (uint64_t)frags; in.resends = (uint64_t)resends;
    return ns_verdict(&in);
}

static void test_netstats(void)
{
    CHECK(ns_loss_pm(0, 0) == 0);
    CHECK(ns_loss_pm(40, 41) == 0);            /* a pong of a ping from before the window */
    CHECK(ns_loss_pm(40, 39) == 25);
    CHECK(ns_loss_pm(40, 0) == 1000);
    CHECK(ns_resend_pm(19, 19) == -1);
    CHECK(ns_resend_pm(100, 5) == 50);
    CHECK(ns_resend_pm(20, 40) == 1000);
    CHECK(ns_rate(10000, 10000) == 1000);
    CHECK(ns_rate(5, 0) == 0);

    CHECK(verdict(40, 5, 100, 40, 40, 500, 0) == NSV_GOOD);
    CHECK(verdict(40, 5, 100, 7, 7, 0, 0) == NSV_MEASURING);
    CHECK(verdict(40, 5, 3000, 7, 0, 0, 0) == NSV_LOST);      /* lost wins over measuring */
    CHECK(verdict(40, 5, 2999, 40, 40, 0, 0) == NSV_UNSTABLE); /* silent for a second */
    CHECK(verdict(199, 5, 100, 40, 40, 0, 0) == NSV_GOOD);
    CHECK(verdict(200, 5, 100, 40, 40, 0, 0) == NSV_UNSTABLE);
    CHECK(verdict(399, 5, 100, 40, 40, 0, 0) == NSV_UNSTABLE);
    CHECK(verdict(400, 5, 100, 40, 40, 0, 0) == NSV_BAD);
    CHECK(verdict(40, 59, 100, 40, 40, 0, 0) == NSV_GOOD);
    CHECK(verdict(40, 60, 100, 40, 40, 0, 0) == NSV_UNSTABLE);
    CHECK(verdict(40, 5, 100, 100, 99, 0, 0) == NSV_GOOD);    /* 1.0 % lost */
    CHECK(verdict(40, 5, 100, 100, 98, 0, 0) == NSV_UNSTABLE);/* 2.0 % */
    CHECK(verdict(40, 5, 100, 100, 91, 0, 0) == NSV_UNSTABLE);/* 9.0 % */
    CHECK(verdict(40, 5, 100, 100, 90, 0, 0) == NSV_BAD);     /* 10 % */
    CHECK(verdict(40, 5, 100, 40, 40, 100, 4) == NSV_GOOD);
    CHECK(verdict(40, 5, 100, 40, 40, 100, 5) == NSV_UNSTABLE);
    CHECK(verdict(40, 5, 100, 40, 40, 100, 15) == NSV_BAD);
    CHECK(verdict(40, 5, 100, 40, 40, 19, 19) == NSV_GOOD);   /* too few fragments to judge */
    CHECK(!strcmp(ns_verdict_word(NSV_BAD), "bad"));
}

#define T0 1000u

static void test_savenag(void)
{
    SnState s;
    uint32_t t = T0;
    int32_t d0 = sn_day_key(10, 0, 1, 12);   /* Spring 10, year 1, noon */
    int shown = 0, i;

    CHECK(sn_day_key(1, 0, 1, 6) == 120);
    CHECK(sn_day_key(1, 0, 1, 5) == 119);     /* before 6:00: still the day before */
    CHECK(sn_day_key(30, 3, 0, 12) == 119);   /* Winter 30 of year 0 is the day before */
    CHECK(sn_days_clamp(0) == 1 && sn_days_clamp(9) == 7 && sn_days_clamp(3) == 3);

    sn_reset(&s);
    CHECK(sn_days_since(&s, d0) == -1);
    CHECK(!sn_frame(&s, 1, d0, 1, 1, 3, t));  /* the load is the reference */
    CHECK(s.inWorld && s.refDay == d0 && !s.saved);
    CHECK(!sn_frame(&s, 1, d0 + 2, 1, 1, 3, t += 100000));   /* 2 days: not yet */
    CHECK(!sn_frame(&s, 1, d0 + 3, 1, 1, 3, t += 1000));     /* 3 days: starts to settle */
    CHECK(!sn_frame(&s, 1, d0 + 3, 1, 1, 3, t += SN_SETTLE_MS - 1));
    CHECK(sn_frame(&s, 1, d0 + 3, 1, 1, 3, t += 1));         /* settled: shown once */
    for (i = 0; i < 100; i++) shown += sn_frame(&s, 1, d0 + 3, 1, 1, 3, t += 1000);
    CHECK(shown == 0);                                       /* not again that day */
    CHECK(!sn_frame(&s, 1, d0 + 4, 1, 1, 3, t += 1000));
    CHECK(sn_frame(&s, 1, d0 + 4, 1, 1, 3, t += SN_SETTLE_MS));   /* once more on the next day */
    CHECK(sn_days_since(&s, d0 + 4) == 4);

    sn_saved(&s, d0 + 4);                                    /* a save resets it */
    CHECK(s.saved && s.refDay == d0 + 4 && sn_days_since(&s, d0 + 4) == 0);
    for (i = 0, shown = 0; i < 50; i++) shown += sn_frame(&s, 1, d0 + 6, 1, 1, 3, t += 1000);
    CHECK(shown == 0);
    CHECK(!sn_frame(&s, 1, d0 + 7, 1, 1, 3, t += 1000));
    CHECK(sn_frame(&s, 1, d0 + 7, 1, 1, 3, t += SN_SETTLE_MS));

    /* off, or a longer setting: nothing */
    for (i = 0, shown = 0; i < 50; i++) shown += sn_frame(&s, 1, d0 + 8, 1, 0, 3, t += 1000);
    CHECK(shown == 0);
    for (i = 0, shown = 0; i < 50; i++) shown += sn_frame(&s, 1, d0 + 8, 1, 1, 5, t += 1000);
    CHECK(shown == 0);

    /* no guest ever in this world: nothing; a guest that joined and left still counts */
    sn_reset(&s);
    for (i = 0, shown = 0; i < 50; i++) shown += sn_frame(&s, 1, d0 + (i > 0 ? 5 : 0), 0, 1, 3, t += 1000);
    CHECK(shown == 0);
    CHECK(!sn_frame(&s, 1, d0 + 5, 1, 1, 3, t += 1000));     /* a guest connects */
    CHECK(sn_frame(&s, 1, d0 + 5, 0, 1, 3, t += SN_SETTLE_MS)); /* and leaves again */

    /* back at the title, then a load: counts from the loaded day; an older day moves the reference */
    CHECK(!sn_frame(&s, 0, 0, 0, 1, 3, t += 1000));
    CHECK(!s.inWorld);
    CHECK(!sn_frame(&s, 1, d0 - 20, 1, 1, 3, t += 1000));
    CHECK(s.refDay == d0 - 20 && !s.saved && s.hadGuest);
    sn_saved(&s, d0 - 19);
    CHECK(!sn_frame(&s, 1, d0 - 25, 1, 1, 3, t += 1000));    /* an older save loaded without a title */
    CHECK(s.refDay == d0 - 25);
    /* a save outside a world is ignored */
    sn_reset(&s);
    sn_saved(&s, d0);
    CHECK(!s.saved && !s.inWorld);
    /* the millisecond clock wrapping */
    sn_reset(&s);
    sn_frame(&s, 1, d0, 1, 1, 1, 0xFFFFF000u);
    CHECK(!sn_frame(&s, 1, d0 + 1, 1, 1, 1, 0xFFFFF000u));
    CHECK(sn_frame(&s, 1, d0 + 1, 1, 1, 1, 0xFFFFF000u + SN_SETTLE_MS));
}

int main(void)
{
    test_netstats();
    test_savenag();
    printf("netsave_test: %d checks, %d failed\n", s_n, s_fail);
    return s_fail != 0;
}
