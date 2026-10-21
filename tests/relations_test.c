/* relations_rules.h test: the guest's em.bin answers, the guarded game-flag fields and the invite-menu
 * recognition on a hand-built bank. Build + run: cmd //c "C:\abs\path\tests\build_tests.bat" */
#include "relations_rules.h"
#include <stdio.h>
#include <string.h>

static int g_fail;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint8_t bank[0x400];
static uint8_t ro[REL_ROSTER_SIZE];

/* a roster with the given ids; char 27 + k gets kind 7 + k, spot 10 + k */
static void build_roster(int n, const int *ids)
{
    int i;
    memset(ro, 0, sizeof ro);
    ro[REL_ROSTER_COUNT] = (uint8_t)n;
    ro[REL_ROSTER_FLAGS] = 2;
    for (i = 0; i < n; i++) { ro[REL_ROSTER_IDS + 2 * i] = (uint8_t)ids[i]; ro[REL_ROSTER_IDS + 2 * i + 1] = 0; }
    for (i = 0; i < REL_TRAV_N; i++) { ro[REL_ROSTER_STATE + 8 * i + 1] = (uint8_t)(7 + i); ro[REL_ROSTER_STATE + 8 * i + 2] = (uint8_t)(10 + i); }
}
static int has(int c, const uint8_t *v) { return v[c - REL_TRAV_FIRST]; }
static void w16(uint32_t at, uint32_t v) { bank[at] = (uint8_t)v; bank[at + 1] = (uint8_t)(v >> 8); }

/* a bank like the shipped villager banks: type 46 -> "CALL body; RET"; the body sets the rows and shows
 * a 5-row PROMPT_CHOICE. Returns the pc after the first SetChoiceVisibleBit. */
#define T_SLOTS  74
#define E_PC     0x200
#define BODY     0x210
static uint32_t build_bank(uint32_t choiceOp, uint32_t rows, int entryIsCall, int evalBetween)
{
    uint32_t p = BODY, after;
    memset(bank, 0, sizeof bank);
    w16(4 * 46, 1);                       /* one type-46 entry */
    w16(4 * 46 + 2, 0x180);               /* its list */
    w16(0x180, 1);                        /* key count */
    w16(0x182, E_PC);                     /* event pc */
    w16(E_PC, entryIsCall ? 0xFFFE : 0xFFFB);
    w16(E_PC + 2, BODY);
    w16(E_PC + 4, 0xFFFF);                /* RET */
    w16(p, 612); w16(p + 2, 2); w16(p + 4, 0x300); w16(p + 6, 0x302); p += 8;   /* SetChoiceVisibleBit(0, ...) */
    after = p;
    w16(p, 0xFFFE); w16(p + 2, 0x340); p += 4;                                  /* CALL copy51 */
    if (evalBetween) { w16(p, 0xFFFB); w16(p + 2, 0x304); p += 4; }             /* EVAL */
    w16(p, 612); w16(p + 2, 2); w16(p + 4, 0x306); w16(p + 6, 0x308); p += 8;   /* SetChoiceVisibleBit(2, reg1) */
    w16(p, choiceOp); w16(p + 2, rows);                                         /* the menu */
    return after;
}

int main(void)
{
    int v = -1;
    uint32_t pc;

    /* em.bin answers */
    CHECK(rel_em_guest(49, REL_AT_OP371, &v) && v == 1, "EV_PROPOSE_DISABLE reads 'disabled' for a guest");
    CHECK(rel_em_guest(77, REL_AT_T45, &v) && v == 0, "EV_DATE_START is not chosen for a guest");
    CHECK(rel_em_guest(86, REL_AT_T45, &v) && v == 0, "EV_CHILD_BIRTH is not chosen for a guest");
    CHECK(rel_em_guest(79, REL_AT_OP371, &v) && v == 0, "EV_DATE_COOKIE_WAIT reads false");
    CHECK(!rel_em_guest(126, REL_AT_T45, &v), "EV_MYSHOP (a shop talk) is the game's own");
    CHECK(!rel_em_guest(72, REL_AT_T45, &v), "EV_EXCLAMATION is the game's own");
    CHECK(!rel_em_guest(-1, REL_AT_T45, &v), "the default entry is the game's own");
    CHECK(!rel_em_guest(162, REL_AT_T45, &v), "the friendship-milestone talks stay shared");

    /* guarded fields */
    CHECK(rel_var_guarded(198, 5), "REG_WIFE_ID");
    CHECK(rel_var_guarded(202, 1) && rel_var_guarded(196, 4), "a field overlapping REG_WIFE_ID");
    CHECK(!rel_var_guarded(203, 1) && !rel_var_guarded(193, 5), "the fields next to REG_WIFE_ID");
    CHECK(rel_var_guarded(254, 5) && rel_var_guarded(220, 3), "REG_CHILD_ID / REG_CHILD_NUM");
    CHECK(rel_var_guarded(1712, 1) && rel_var_guarded(1597, 1) && rel_var_guarded(1578, 9), "confession and the date appointment");
    CHECK(!rel_var_guarded(162, 9) && !rel_var_guarded(153, 9), "REG_SUBEV_NOW / RSV are not romance");
    CHECK(!rel_var_guarded(1598, 1) && !rel_var_guarded(2880, 1), "after FLG_KOKUHAKU_NOW; FLG_JUST_MARRIED_MODE (town events)");
    CHECK(!rel_var_guarded(198, 0), "width 0");
    CHECK(rel_var_guarded(0, 4096), "a whole-range write");

    /* the host's town events */
    CHECK(rel_hosts_town_bank(107) && rel_hosts_town_bank(118) && rel_hosts_town_bank(125) && rel_hosts_town_bank(143),
          "EV_SUBEV_MRG_<candidate>, MRG_n and JUST_MARRIED banks");
    CHECK(!rel_hosts_town_bank(106) && !rel_hosts_town_bank(144) && !rel_hosts_town_bank(48) && !rel_hosts_town_bank(212),
          "the other town events, the requests and the story");

    /* the invite menu */
    pc = build_bank(REL_OP_CHOICE, 5, 1, 0);
    CHECK(rel_type_entry_pc(bank, sizeof bank, T_SLOTS, 46) == E_PC, "type-46 entry pc");
    CHECK(rel_type_entry_pc(bank, sizeof bank, 46, 46) == -1, "type 46 needs more than 46 type slots");
    CHECK(rel_type_entry_pc(bank, sizeof bank, T_SLOTS, 45) == -1, "no type-45 entry");
    CHECK(rel_next_choice(bank, sizeof bank, pc) == (0x10000 | 5), "next menu: 5-row PROMPT_CHOICE (%X)", (unsigned)rel_next_choice(bank, sizeof bank, pc));
    CHECK(rel_is_invite_menu(bank, sizeof bank, T_SLOTS, pc, E_PC + 4), "the invite menu");
    CHECK(!rel_is_invite_menu(bank, sizeof bank, T_SLOTS, pc, E_PC + 8), "another frame");
    CHECK(!rel_is_invite_menu(bank, sizeof bank, T_SLOTS, pc, 0), "no frame");
    pc = build_bank(REL_OP_CHOICE_F, 5, 1, 0);
    CHECK(rel_next_choice(bank, sizeof bank, pc) == 5 && !rel_is_invite_menu(bank, sizeof bank, T_SLOTS, pc, E_PC + 4), "a forced menu is not it");
    pc = build_bank(REL_OP_CHOICE, 4, 1, 0);
    CHECK(!rel_is_invite_menu(bank, sizeof bank, T_SLOTS, pc, E_PC + 4), "a 4-row menu is not it");
    pc = build_bank(REL_OP_CHOICE, 5, 0, 0);
    CHECK(!rel_is_invite_menu(bank, sizeof bank, T_SLOTS, pc, E_PC + 4), "an entry that is not a CALL");
    pc = build_bank(REL_OP_CHOICE, 5, 1, 1);
    CHECK(rel_next_choice(bank, sizeof bank, pc) == -1 && !rel_is_invite_menu(bank, sizeof bank, T_SLOTS, pc, E_PC + 4), "an EVAL before the menu stops the scan");
    CHECK(rel_next_choice(bank, 0x100, BODY) == -1, "past the bank's end");
    CHECK(REL_INVITE_HIDE == 0x0D, "rows 0 (festival date), 2 (date), 3 (confession)");

    /* the daily travellers: the guest's records against the host's list */
    {
        static const int list1[] = { 24, 30, 41 }, list2[] = { 24, 33 };
        RelRosterSig cur, built;
        uint8_t have[REL_TRAV_N], keep[REL_TRAV_N], drop[REL_TRAV_N];
        build_roster(3, list1);
        rel_roster_sig(ro, &cur);
        CHECK(cur.count == 3 && cur.ids[1] == 30 && rel_sig_listed(&cur, 41) && !rel_sig_listed(&cur, 33), "roster ids");
        CHECK(cur.kind[30 - 24] == 13 && cur.spot[30 - 24] == 16 && cur.kind[33 - 24] == 0, "kind / spot of the listed only");
        memset(have, 0, sizeof have); memset(keep, 0, sizeof keep);
        have[24 - 24] = have[30 - 24] = have[41 - 24] = 1;
        CHECK(!rel_roster_plan(&cur, NULL, have, keep, drop), "records match the list (first look)");
        built = cur;
        CHECK(!rel_roster_plan(&cur, &built, have, keep, drop), "records match the list they were made from");
        /* the host rolls a new list */
        build_roster(2, list2);
        rel_roster_sig(ro, &cur);
        CHECK(rel_roster_plan(&cur, &built, have, keep, drop), "a new list: remake");
        CHECK(!has(24, drop) && has(30, drop) && has(41, drop), "Barrett (24, listed) stays; 30 and 41 go (%d %d %d)", has(24, drop), has(30, drop), has(41, drop));
        CHECK(rel_roster_plan(&cur, NULL, have, keep, drop), "unknown origin: 33 has no record, 30 is not listed");
        /* a companion traveller nobody listed stays */
        memset(have, 0, sizeof have); memset(keep, 0, sizeof keep);
        have[24 - 24] = have[33 - 24] = 1; have[35 - 24] = keep[35 - 24] = 1;
        CHECK(!rel_roster_plan(&cur, &cur, have, keep, drop), "a companion's record is not a mismatch");
        /* same ids, another spot rolled: remake the listed one */
        built = cur;
        ro[REL_ROSTER_STATE + 8 * (33 - 24) + 2] ^= 0x55;
        rel_roster_sig(ro, &cur);
        CHECK(rel_roster_plan(&cur, &built, have, keep, drop) && has(33, drop) && !has(24, drop) && !has(35, drop),
              "a new spot remakes 33, keeps 24 and the companion");
        /* a listed traveller without a record */
        memset(have, 0, sizeof have);
        have[24 - 24] = 1;
        CHECK(rel_roster_plan(&cur, &cur, have, keep, drop) && !has(24, drop), "33 missing: remake (nothing to drop)");
        /* an empty list (travellers off): every record but a companion goes */
        build_roster(0, list1);
        rel_roster_sig(ro, &cur);
        memset(have, 1, sizeof have); memset(keep, 0, sizeof keep); keep[40 - 24] = 1;
        CHECK(rel_roster_plan(&cur, NULL, have, keep, drop) && has(24, drop) && has(26, drop) && !has(40, drop) && has(47, drop),
              "empty list: all go but the companion");
        ro[REL_ROSTER_COUNT] = 200;
        rel_roster_sig(ro, &cur);
        CHECK(cur.count == 8, "count clamped to 8");
    }

    /* host-only and per-player talk flags */
    CHECK(rel_birth_talk_bit(566, 1) && rel_birth_talk_bit(570, 1) && rel_birth_talk_bit(589, 1), "FLG_PLAYER_BIRTH_TALK_*");
    CHECK(!rel_birth_talk_bit(565, 1) && !rel_birth_talk_bit(590, 1) && !rel_birth_talk_bit(570, 2), "not a birthday talk flag");
    CHECK(REL_GF_DATE_DISABLE == 1039, "FLG_DATE_DISABLE");

    if (g_fail) { printf("relations_test: %d FAILURES\n", g_fail); return 1; }
    printf("relations_test: ALL OK\n");
    return 0;
}
