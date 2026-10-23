/* noescape: the "Disable Escape" rule (src/noescape_logic.h, DESIGN.md section 14, Disable Escape):
 * which value refuses which Escape, the toast text and the toast pacing.
 * Build + run: cmd //c "C:\abs\path\tests\build_tests.bat" */
#include <stdio.h>
#include <string.h>
#include "noescape_logic.h"

static int g_fail;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

int main(void)
{
    int mode, boss;

    /* the stored value: anything unknown is Off (an ini typo, a newer host's value) */
    CHECK(ne_clamp(0) == NE_OFF && ne_clamp(1) == NE_BOSS && ne_clamp(2) == NE_ALWAYS, "the three values");
    CHECK(ne_clamp(-1) == NE_OFF && ne_clamp(3) == NE_OFF && ne_clamp(999) == NE_OFF, "unknown = Off");
    CHECK(!strcmp(ne_value_name(NE_OFF), "Off") && !strcmp(ne_value_name(NE_BOSS), "Boss battles")
          && !strcmp(ne_value_name(NE_ALWAYS), "Always") && !strcmp(ne_value_name(7), "Off"), "panel names");

    /* Off never refuses */
    for (boss = 0; boss < 2; boss++) CHECK(ne_refuse(NE_OFF, 1, 1, boss) == 0, "Off, boss %d", boss);

    /* Boss battles: only while a boss fight runs in the player's room */
    CHECK(ne_refuse(NE_BOSS, 1, 1, 0) == 0, "Boss battles, no boss: allowed");
    CHECK(ne_refuse(NE_BOSS, 1, 1, 1) == NE_BOSS, "Boss battles, boss fight: refused");

    /* Always: everywhere */
    CHECK(ne_refuse(NE_ALWAYS, 1, 1, 0) == NE_ALWAYS, "Always, no boss: refused");
    CHECK(ne_refuse(NE_ALWAYS, 1, 1, 1) == NE_ALWAYS, "Always, boss fight: refused");

    /* alone (nobody shares the world) and anyone but this PC's player: the game decides */
    for (mode = 0; mode < NE_COUNT; mode++)
        for (boss = 0; boss < 2; boss++) {
            CHECK(ne_refuse(mode, 0, 1, boss) == 0, "no session, mode %d boss %d", mode, boss);
            CHECK(ne_refuse(mode, 1, 0, boss) == 0, "not this PC's player, mode %d boss %d", mode, boss);
        }
    CHECK(ne_refuse(5, 1, 1, 1) == 0, "an unknown value acts as Off");

    /* the toast says which rule refused it */
    CHECK(!strcmp(ne_toast(NE_ALWAYS), "Escape is disabled by the host"), "Always toast");
    CHECK(!strcmp(ne_toast(NE_BOSS), "Escape is disabled by the host during boss battles"), "boss toast");

    /* one toast per press: the first always, then not before NE_TOAST_GAP_MS */
    CHECK(ne_toast_due(100, 0, 0), "first toast");
    CHECK(!ne_toast_due(100 + NE_TOAST_GAP_MS - 1, 100, 1), "too soon");
    CHECK(ne_toast_due(100 + NE_TOAST_GAP_MS, 100, 1), "after the gap");
    CHECK(ne_toast_due(5u, 0xFFFFF000u, 1) && !ne_toast_due(5u, 0xFFFFFF00u, 1), "GetTickCount wrap");

    if (g_fail) { printf("noescape_test: %d FAILED\n", g_fail); return 1; }
    printf("noescape_test: all passed\n");
    return 0;
}
