/* Level scaling with the player count (src/lvlscale.h, DESIGN.md section 10 "Level scaling with the
 * player count"): the levels added, the scale-once rule, the summon test, the undo for a tamed monster
 * and the tame roll's level.
 * Build + run: cmd //c "C:\abs\path\tests\build_tests.bat" */
#include <stdio.h>
#include "lvlscale.h"

static int g_fail;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

int main(void)
{
    LvsBase a, b, c;
    LvsDelta d;

    /* the panel's values */
    CHECK(lvs_pct_clamp(-5) == 0 && lvs_pct_clamp(0) == 0, "clamped at 0");
    CHECK(lvs_pct_clamp(10) == 10 && lvs_pct_clamp(12) == 10 && lvs_pct_clamp(13) == 15, "steps of 5");
    CHECK(lvs_pct_clamp(50) == 50 && lvs_pct_clamp(999) == 50, "clamped at 50");

    /* levels added */
    CHECK(lvs_add_levels(20, 10, 1) == 0, "alone: none");
    CHECK(lvs_add_levels(20, 10, 0) == 0, "no session: none");
    CHECK(lvs_add_levels(20, 0, 4) == 0, "factor 0: none");
    CHECK(lvs_add_levels(20, 10, 2) == 2, "level 20, +10%%, two players: +2 (%d)", lvs_add_levels(20, 10, 2));
    CHECK(lvs_add_levels(20, 10, 4) == 6, "level 20, +10%%, four players: +6");
    CHECK(lvs_add_levels(15, 10, 2) == 2, "1.5 rounds to 2");
    CHECK(lvs_add_levels(14, 10, 2) == 1, "1.4 rounds to 1");
    CHECK(lvs_add_levels(3, 10, 2) == 1, "at least one level");
    CHECK(lvs_add_levels(300, 10, 3) == 60, "level 300, +10%%, three players: +60");
    CHECK(lvs_add_levels(1000, 50, 4) == LVS_ADD_MAX, "capped at %d levels", LVS_ADD_MAX);
    CHECK(lvs_add_levels(LVS_LEVEL_CAP - 3, 50, 4) == 3, "up to the level cap");
    CHECK(lvs_add_levels(LVS_LEVEL_CAP, 50, 4) == 0, "at the cap: none");
    CHECK(lvs_add_levels(0, 10, 2) == 0, "no level: none");

    /* scale once */
    CHECK(lvs_should_scale(1, 2, 10, 500, 500, 0), "fresh, unhurt, two players");
    CHECK(!lvs_should_scale(0, 2, 10, 500, 500, 0), "option off");
    CHECK(!lvs_should_scale(1, 1, 10, 500, 500, 0), "alone");
    CHECK(!lvs_should_scale(1, 2, 0, 500, 500, 0), "factor 0");
    CHECK(!lvs_should_scale(1, 2, 10, 500, 500, 1), "already tracked or mirrored on this visit");
    CHECK(!lvs_should_scale(1, 2, 10, 499, 500, 0), "hurt");
    CHECK(!lvs_should_scale(1, 2, 10, 0, 0, 0), "no stats");

    /* summons copy the caster's raised level */
    CHECK(lvs_summon_like(66, 66), "same level (minion)");
    CHECK(lvs_summon_like(62, 66), "15/16 (summon effect)");
    CHECK(lvs_summon_like(58, 66), "7/8 (summon effect)");
    CHECK(!lvs_summon_like(60, 66), "another level");
    CHECK(!lvs_summon_like(60, 0), "no raised caster");

    /* raise, then undo */
    a.hp = 1200; a.str = 0x05000000u | 40; a.intl = 30; a.vit = 50; a.level = 20; a.xp = 180;
    a.atk = 80; a.def = 60; a.mat = 60; a.mdf = 40;
    b = a;
    b.hp += 130; b.str += 9; b.intl += 4; b.vit += 5; b.level += 2; b.xp += 17; b.atk += 12; b.def += 4; b.mat += 8; b.mdf += 6;
    d = lvs_diff(&a, &b);
    CHECK(d.level == 2 && d.hp == 130 && d.str == 9 && d.xp == 17 && d.atk == 12 && d.mdf == 6, "the delta");
    c = b;
    lvs_undo(&c, &d);
    CHECK(c.hp == a.hp && c.str == a.str && c.intl == a.intl && c.vit == a.vit && c.level == a.level && c.xp == a.xp
          && c.atk == a.atk && c.def == a.def && c.mat == a.mat && c.mdf == a.mdf, "undo gives the natural stats back");
    CHECK((c.str & ~LVS_STAT24) == 0x05000000u, "the flag bits above str are kept");
    /* the companion gained a bit meanwhile: the undo never goes below 0 / 1 */
    c = a;
    c.atk = 5; c.hp = 50; c.level = 1; c.xp = 3;
    lvs_undo(&c, &d);
    CHECK(c.atk == 0 && c.hp == 1 && c.level == 1 && c.xp == 0, "clamped at the floor");

    /* the tame roll's level */
    CHECK(lvs_tame_level(22, 22, 2) == 20, "raised: the natural level");
    CHECK(lvs_tame_level(23, 22, 2) == 23, "changed since: as it is");
    CHECK(lvs_tame_level(22, 22, 0) == 22, "not raised: as it is");

    if (g_fail) { printf("lvlscale_test: %d FAILED\n", g_fail); return 1; }
    printf("lvlscale_test: all passed\n");
    return 0;
}
