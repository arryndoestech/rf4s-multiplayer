/* relations_rules.h test: the guest's em.bin answers, the guarded game-flag fields and the invite-menu
 * recognition on a hand-built bank. Build + run: cmd //c "C:\abs\path\tests\build_tests.bat" */
#include "relations_rules.h"
#include <stdio.h>
#include <string.h>

static int g_fail;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint8_t bank[0x400];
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

    if (g_fail) { printf("relations_test: %d FAILURES\n", g_fail); return 1; }
    printf("relations_test: ALL OK\n");
    return 0;
}
