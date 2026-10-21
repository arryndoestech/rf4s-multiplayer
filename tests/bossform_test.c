/* Boss form changes (src/bossform.h, DESIGN.md section 10 "Form changes"): which char the authority
 * streams during a form-change cinematic, which recipe a mirror replays, which own boss binds to a
 * streamed later form, and the plain-mirror wait after a story defeat.
 * Build + run: cmd //c "C:\abs\path\tests\build_tests.bat" */
#include <stdio.h>
#include "monsters.h"
#include "bossform.h"

static int g_fail;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

int main(void)
{
    /* form lines */
    CHECK(bf_same_line(228, 229) && bf_same_line(229, 228), "Ambrosia's pupa and butterfly");
    CHECK(bf_same_line(189, 220) && bf_same_line(189, 221) && bf_same_line(220, 221), "Raccoon / Magnuto");
    CHECK(!bf_same_line(228, 230) && !bf_same_line(239, 236) && !bf_same_line(236, 237), "other bosses and the story phases (new actors)");
    CHECK(bf_same_line(205, 205) && !bf_same_line(205, 206), "a char is its own line");

    /* the shown form on the authority: ScriptedAction11 writes 229 at the start of its cinematic and
     * holds stats +172 bit 0x100 until the model swap */
    CHECK(bf_shown(228, 229, 0x20 | BF_STATUS_TRANSFORMING) == 228, "during the cinematic the pupa is still shown");
    CHECK(bf_shown(228, 229, 0x20) == 229, "after the swap: the butterfly");
    CHECK(bf_shown(228, 229, 0) == 229, "bit 0x100 clear at once (ScriptedAction02): immediately");
    CHECK(bf_shown(229, 229, BF_STATUS_TRANSFORMING) == 229, "no change");
    CHECK(bf_shown(189, 220, 0) == 220, "Raccoon -> Magnuto");

    /* recipes */
    CHECK(bf_recipe(228, 229) == BF_REFORM, "ScriptedAction11's recipe for the butterfly");
    CHECK(bf_recipe(189, 220) == BF_KEEP && bf_recipe(220, 221) == BF_KEEP, "ScriptedAction02 / 00");
    CHECK(bf_recipe(229, 229) == BF_NONE, "same char: nothing");
    CHECK(bf_recipe(228, 0) == BF_NONE && bf_recipe(228, 300) == BF_NONE && bf_recipe(228, 47) == BF_NONE, "not a monster char");

    /* binding an own boss to a streamed later form (a player who came in after the change) */
    CHECK(bf_bind_ok(228, 229), "own pupa binds to the streamed butterfly");
    CHECK(bf_bind_ok(229, 229) && bf_bind_ok(230, 230), "same char");
    CHECK(!bf_bind_ok(239, 236), "Ethelberd is not bound to Ethelwill (another actor)");

    /* plain-mirror wait */
    CHECK(bf_bind_wait(0, 120) == 120, "normally the own event boss gets 120 ticks");
    CHECK(bf_bind_wait(1, 120) == 0, "after a story defeat here the next phase is shown at once");

    CHECK(MON_VER >= 10, "MON_VER %d", MON_VER);

    if (g_fail) { printf("bossform_test: %d failure(s)\n", g_fail); return 1; }
    printf("bossform_test: all checks passed\n");
    return 0;
}
