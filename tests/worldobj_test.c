/* Standalone test of the puzzle-switch and barn-produce decisions (src/wobj_logic.h; build: tests\build_tests.bat). */
#include <stdio.h>
#include <string.h>
#include "../src/wobj_logic.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

int main(void)
{
    int16_t a[WO_TOUCH_MAX], b[WO_TOUCH_MAX];
    int na = 0, nb = 0, i;
    WoTouchSet s;

    /* sets */
    CHECK(wo_add(a, &na, 352) && wo_add(a, &na, 467) && wo_add(a, &na, 352) && na == 2);
    CHECK(wo_add(b, &nb, 467) && wo_add(b, &nb, 352));
    CHECK(wo_set_equal(a, na, b, nb));                 /* order does not matter */
    CHECK(!wo_set_equal(a, na, b, 1));
    CHECK(wo_set_equal(a, 0, b, 0));
    for (i = 0; i < 20; i++) wo_add(b, &nb, (int16_t)(1000 + i));
    CHECK(nb == WO_TOUCH_MAX);                          /* full: no overflow */
    CHECK(!wo_add(b, &nb, 2000));

    /* another player's touch counts only on its place, while fresh */
    memset(&s, 0, sizeof s);
    s.room = 467; s.place = 0; s.rx = 100; s.n = 1; s.ids[0] = 454;
    CHECK(wo_touch_counts(&s, 467, 0, 150, 454));
    CHECK(!wo_touch_counts(&s, 467, 0, 150, 455));      /* another switch */
    CHECK(!wo_touch_counts(&s, 468, 0, 150, 454));      /* another room */
    CHECK(!wo_touch_counts(&s, 467, 7, 150, 454));      /* another maze place */
    CHECK(!wo_touch_counts(&s, 467, 0, 100 + WO_TOUCH_STALE, 454));   /* nobody refreshed it */
    s.n = 0;
    CHECK(!wo_touch_counts(&s, 467, 0, 150, 454));      /* released */
    s.n = 1; s.rx = 0xFFFFFFF0u;
    CHECK(wo_touch_counts(&s, 467, 0, 5, 454));         /* tick wrap */

    /* sprite frames */
    CHECK(wo_switch_frame(1, 0, 1, 0) == 1 && wo_switch_frame(1, 0, 0, 1) == 0);   /* hold-down: the touch */
    CHECK(wo_switch_frame(1, 1, 1, 1) == 1 && wo_switch_frame(1, 1, 0, 0) == 0);
    CHECK(wo_switch_frame(0, 0, 0, 1) == 1 && wo_switch_frame(0, 0, 1, 0) == 0);   /* stays down, type 46: the flag set */
    CHECK(wo_switch_frame(0, 1, 0, 0) == 1 && wo_switch_frame(0, 1, 0, 1) == 0);   /* type 63: the flag clear */

    /* produce: first claim of the day wins */
    CHECK(wo_produce_grant(0x1000, 0, 77, 77));
    CHECK(!wo_produce_grant(0x1001, 0, 77, 77));        /* rolled today */
    CHECK(!wo_produce_grant(0x0000, 0, 77, 77));        /* empty record */
    CHECK(!wo_produce_grant(0x1000, 1, 77, 77));        /* today's item still in the host's slot */
    CHECK(!wo_produce_grant(0x1000, 0, 76, 77));        /* asked for another day */

    /* barn stream source */
    CHECK(wo_take_source(0, 2, -1, 0));                 /* host, nothing followed yet */
    CHECK(wo_take_source(1, 2, -1, 0));                 /* host elsewhere: the lowest guest */
    CHECK(wo_take_source(0, 2, 1, 1));                  /* the host arrives: it wins */
    CHECK(!wo_take_source(1, 2, 0, 1));                 /* while the host streams, guest 1 does not */
    CHECK(wo_take_source(1, 2, 0, 0));                  /* the host stopped: guest 1 takes over */
    CHECK(!wo_take_source(2, 2, -1, 0) && !wo_take_source(3, 2, -1, 0));   /* never itself or a higher index */
    CHECK(!wo_take_source(0, 0, -1, 0));                /* the host follows nobody */

    printf(fails ? "%d FAILED\n" : "worldobj: all passed\n", fails);
    return fails != 0;
}
