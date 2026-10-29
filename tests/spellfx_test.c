/* spellfx.h test: which effect kinds and op 42 actions are cast on a puppet, the healing spells' visual table,
 * Cure's companion reach, the cast numbering (take-over, gaps, old messages), the due rule and the pair rule;
 * plus the PlayerFx / PlayerFxBlock / MsgCompanions layout. Build + run: cmd //c "C:\abs\path\tests\build_tests.bat" */
#include "spellfx.h"
#include "companions.h"
#include <stdio.h>
#include <stddef.h>

static int g_fail;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

static void test_kinds(void)
{
    /* every player spell kind of as_atk_magic_* (rf3ParamMagic, DESIGN.md section 7 "Spells") */
    static const uint16_t cast[] = { 0, 1, 2, 8, 9, 10, 16, 17, 19, 24, 25, 26, 32, 33, 34, 39, 40, 41, 48, 87, 446,
                                     171, 177, 178, 185, 191 };
    static const uint16_t party[] = { 46, 47, 48, 50, 51, 52 };
    int i;
    for (i = 0; i < (int)(sizeof cast / sizeof cast[0]); i++)
        CHECK(sfx_kind_replayable(cast[i]) || sfx_party_kind(cast[i], NULL), "kind %u is shown", cast[i]);
    for (i = 0; i < (int)(sizeof party / sizeof party[0]); i++)
        CHECK(sfx_party_kind(party[i], NULL), "kind %u has healing visuals", party[i]);
    /* the broadcasts are never cast as kinds (they would heal or alert this PC's party / hostiles) */
    CHECK(!sfx_kind_replayable(46) && !sfx_kind_replayable(47) && !sfx_kind_replayable(50) && !sfx_kind_replayable(52), "broadcast kinds");
    CHECK(!sfx_kind_replayable(49) && !sfx_party_kind(49, NULL), "49 (not a player spell) neither");
    CHECK(!sfx_kind_replayable(246) && !sfx_kind_replayable(348) && !sfx_kind_replayable(309), "summon / xp / homing to the player");
    CHECK(!sfx_kind_replayable(SFX_EFFECT_KINDS) && !sfx_kind_replayable(0xFFFF), "past the table");
}

static void test_party(void)
{
    SfxParty p;
    CHECK(sfx_party_kind(46, &p) && p.slot == 14 && p.w24 == 2048 && p.companions && p.nearOnly && p.srcAt40 && !p.soundEach
          && p.sound == 0x100225Du, "Cure");
    CHECK(sfx_party_kind(47, &p) && p.slot == 14 && p.w24 == 3072 && p.companions && !p.nearOnly && p.srcAt40, "Cure All");
    CHECK(sfx_party_kind(48, &p) && p.slot == 14 && p.w24 == 4096 && !p.companions, "Master Cure: the caster only");
    CHECK(sfx_party_kind(51, &p) && p.slot == 15 && p.sound == 0x1002263u && p.soundEach && !p.srcAt40 && !p.nearOnly, "Medi");
    CHECK(!sfx_party_kind(0, &p), "fireball is no healing spell");
    /* Monster_DistanceToTileTarget: 1629/4096 of the shorter + 3934/4096 of the longer axis */
    CHECK(sfx_oct_dist(0, 0) == 0, "0");
    CHECK(sfx_oct_dist(4096, 0) == 3934, "one unit along x: %d", sfx_oct_dist(4096, 0));
    CHECK(sfx_oct_dist(-4096, 4096) == 1629 + 3934, "diagonal: %d", sfx_oct_dist(-4096, 4096));
    CHECK(sfx_oct_dist(0, 62 << 12) < SFX_NEAR_Q12 && sfx_oct_dist(0, 63 << 12) >= SFX_NEAR_Q12, "Cure reaches ~62 units straight");
}

static void test_actions(void)
{
    static const uint16_t yes[] = { 48, 49, 50, 51, 52, 53, 54, 55, 56, 57, 59, 60, 66, 67, 68, 69, 70, 92, 94 };
    static const uint16_t no[] = { 0, 2, 3, 47, 58, 61, 62, 65, 71, 93, 95, 97, 140, 490 };
    int i;
    for (i = 0; i < (int)(sizeof yes / sizeof yes[0]); i++) CHECK(sfx_action_replayable(yes[i]), "action %u", yes[i]);
    for (i = 0; i < (int)(sizeof no / sizeof no[0]); i++) CHECK(!sfx_action_replayable(no[i]), "not action %u", no[i]);
}

static void test_numbering(void)
{
    int init = 0;
    uint8_t last = 0;
    CHECK(sfx_new_casts(&init, &last, 17, PFX_MAX) == 0 && init && last == 17, "first message: taken over, nothing cast");
    CHECK(sfx_new_casts(&init, &last, 17, PFX_MAX) == 0, "same number again");
    CHECK(sfx_new_casts(&init, &last, 18, PFX_MAX) == 1 && last == 18, "one new");
    CHECK(sfx_new_casts(&init, &last, 20, PFX_MAX) == 2 && last == 20, "two new");
    CHECK(sfx_new_casts(&init, &last, 19, PFX_MAX) == 0 && last == 20, "an older message: nothing, number kept");
    CHECK(sfx_new_casts(&init, &last, 30, PFX_MAX) == PFX_MAX && last == 30, "a gap: the newest PFX_MAX");
    last = 254;
    CHECK(sfx_new_casts(&init, &last, 1, PFX_MAX) == 3 && last == 1, "wraps at 256");
}

static void test_due(void)
{
    CHECK(sfx_due(0, 0.0, 0) == SFX_DROP, "no body: dropped");
    CHECK(sfx_due(1, -2.5, 0) == SFX_WAIT, "not there yet: waits");
    CHECK(sfx_due(1, -2.5, SFX_WAIT_MAX) == SFX_DROP, "waited too long");
    CHECK(sfx_due(1, 0.0, 3) == SFX_CAST && sfx_due(1, 1.5, 0) == SFX_CAST, "due");
    CHECK(sfx_due(1, (double)SFX_DUE_LATE, 0) == SFX_CAST, "a second late: still cast");
    CHECK(sfx_due(1, (double)SFX_DUE_LATE + 0.5, 0) == SFX_DROP, "later: dropped (a late arrival sees nothing in flight)");
}

static void test_pairs(void)
{
    CHECK(sfx_pair_rule(-1, -1, 1) == 0, "nobody's effect: not ours");
    CHECK(sfx_pair_rule(0, -1, 1) == 0, "the body's own volume (hurt / push volume) is untouched");
    CHECK(sfx_pair_rule(-1, 0, 0) == 0, "the body as a target (friendly fire, solid players) is untouched");
    CHECK(sfx_pair_rule(1, -1, 1) == 2, "a replayed projectile on a monster: counted without the handler");
    CHECK(sfx_pair_rule(3, -1, 0) == 1, "on anything else: never a hit");
    CHECK(sfx_pair_rule(-1, 1, 0) == 1 && sfx_pair_rule(0, 2, 1) == 1, "a replayed effect as the target: never hit");
}

static void test_layout(void)
{
    CHECK(sizeof(PlayerFx) == 32 && sizeof(PlayerFxBlock) == 132, "PlayerFx %u, block %u", (unsigned)sizeof(PlayerFx), (unsigned)sizeof(PlayerFxBlock));
    CHECK(offsetof(PlayerFx, pseq) == 6 && offsetof(PlayerFx, x) == 12 && offsetof(PlayerFx, rng) == 24, "PlayerFx offsets");
    CHECK(sizeof(PlayerFxVisual) == 21 && sizeof(PlayerFxVisualBlock) == 675, "visual sample %u, block %u", (unsigned)sizeof(PlayerFxVisual), (unsigned)sizeof(PlayerFxVisualBlock));
    CHECK(COMP_MSG_LEN(0) == 815 && COMP_MSG_LEN(COMP_MAX) == (int)sizeof(MsgCompanions), "message lengths %d / %d", COMP_MSG_LEN(0), COMP_MSG_LEN(COMP_MAX));
    CHECK(COMP_MSG_LEN(COMP_MAX) <= 1188, "fits one unreliable datagram (NET_MAX_UNREL)");
}

/* partyheal: which spells reach the other players, how far, the HP change (EffectTask_BindDescriptorAndApply's
 * contact branch, rf3ParamMagic rows as shipped), the target's once-only rule and the message layout */
static void test_heal(void)
{
    static const int16_t tbl[11] = { 0, 60, 180, 320, 460, 600, 700, 1000, 1150, 1300, 2052 };   /* +0x4BB7B0 */
    SfxMagicRow cure = { -50, 0, 4096 }, cureAll = { -500, 0, 6144 }, medi = { 0, 0, 0 }, share = { -1, 2048, 0 }, zero = { 0, 0, 4096 };
    SfxCaster pl = { 1, 1, 10, 100, 55 }, comp = { 0, 0, 0, 0, 200 }, bare = { 1, 0, 0, 100, 200 };
    int32_t a, p;
    int init = 0;
    uint16_t last = 0;
    CHECK(sfx_heal_reach(46) == SFX_REACH_NEAR && sfx_heal_reach(47) == SFX_REACH_MAP, "Cure near, Cure All the map");
    CHECK(sfx_heal_reach(50) == SFX_REACH_MAP && sfx_heal_reach(51) == SFX_REACH_MAP && sfx_heal_reach(52) == SFX_REACH_MAP, "Medi* the map");
    CHECK(sfx_heal_reach(48) == SFX_REACH_NONE, "Master Cure: the caster only");
    CHECK(sfx_heal_reach(0) == SFX_REACH_NONE && sfx_heal_reach(49) == SFX_REACH_NONE && sfx_heal_reach(203) == SFX_REACH_NONE, "no other kind");
    CHECK(sfx_heal_in_reach(SFX_REACH_NEAR, 62 << 12, 0) && !sfx_heal_in_reach(SFX_REACH_NEAR, 64 << 12, 0), "Cure: the long axis counts 3934/4096");
    CHECK(!sfx_heal_in_reach(SFX_REACH_NEAR, 45 << 12, -(45 << 12)) && sfx_heal_in_reach(SFX_REACH_NEAR, 40 << 12, 40 << 12), "Cure: diagonals");
    CHECK(sfx_heal_in_reach(SFX_REACH_MAP, 900 << 12, 900 << 12) && !sfx_heal_in_reach(SFX_REACH_NONE, 0, 0), "map / none");
    /* player caster, INT 100, skill 12 at level 10, level 3: -50 - (((400 + 8192) * 4096 >> 12) + 4096) * 100 >> 12 - 320 */
    CHECK(sfx_heal_amount(46, &cure, &pl, 3, tbl, &a, &p) == 1 && a == -679 && p == 0, "Cure by a player: %d", a);
    CHECK(sfx_heal_amount(47, &cureAll, &comp, 0, tbl, &a, &p) == 1 && a == -800, "Cure All by a companion (MAT 200): %d", a);
    CHECK(sfx_heal_amount(47, &cureAll, &bare, 12, tbl, &a, &p) == 1 && a == -500 - 300 - 1300, "no skills: MAT, level above 10 reads [9]: %d", a);
    CHECK(sfx_heal_amount(50, &medi, &pl, 9, tbl, &a, &p) == 0 && a == 0 && p == 0, "Medi changes no HP");
    CHECK(sfx_heal_amount(46, &zero, &pl, 0, tbl, &a, &p) == 1 && a == -309, "kinds 46..48 compute even with base 0: %d", a);
    CHECK(sfx_heal_amount(60, &share, &pl, 0, tbl, &a, &p) == 2 && p == 328 && sfx_heal_share(1000, p) == -80, "a share row: %d", p);
    CHECK(sfx_heal_new(&init, &last, 5) && !sfx_heal_new(&init, &last, 5) && !sfx_heal_new(&init, &last, 4), "once, never an older one");
    CHECK(sfx_heal_new(&init, &last, 6) && last == 6, "the next one");
    last = 65535;
    CHECK(sfx_heal_new(&init, &last, 1), "across the wrap");
    CHECK(sizeof(PartyHeal) == 24 && sizeof(MsgPartyHeal) == 27, "PartyHeal %u", (unsigned)sizeof(PartyHeal));
    CHECK(offsetof(PartyHeal, kind) == 2 && offsetof(PartyHeal, serial) == 8 && offsetof(PartyHeal, amount) == 14
          && offsetof(PartyHeal, pct_q12) == 18 && offsetof(MsgPartyHeal, h) == 3, "PartyHeal offsets");
}

int main(void)
{
    test_heal();
    test_kinds();
    test_party();
    test_actions();
    test_numbering();
    test_due();
    test_pairs();
    test_layout();
    if (g_fail) { printf("spellfx_test: %d FAILED\n", g_fail); return 1; }
    printf("spellfx_test: all passed\n");
    return 0;
}
