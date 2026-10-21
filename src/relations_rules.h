/* relations_rules.h: the game-independent rules of relations.c (tested offline: tests/relations_test.c).
 * Every id and offset below was read from the shipped data (em.bin / emdeb.bin / rf3.mc) and the
 * RF4S.exe IDB; DESIGN.md section 10c gives the evidence. */
#pragma once
#include <stdint.h>

/* ---- em.bin conditions a guest in the host's world answers itself ----
 * The romance and family talks are rf3.mc "type 45" entries (ConditionTalk45) of the villager's own
 * bank, each keyed by one em.bin entry; NpcAi_ResolveActionEntryType45 (+0x221BB0) plays the first whose
 * condition A holds (CondScript_EvalNamedConditionA +0x23B6A0). Scripts test the same entries with op
 * 371 EvalCondScriptA (+0x1FACA0). The answers below are the "not now" ones: the game then plays its
 * ordinary talk, or its own refusal (the ring: "Oops! I don't have a Double Bed yet."). */
#define REL_AT_T45    0x01   /* asked by the type-45 talk selector */
#define REL_AT_OP371  0x02   /* asked by script op 371 */
typedef struct { int16_t id; uint8_t guest; uint8_t at; } RelEmRule;
static const RelEmRule k_relEm[] = {
    { 47, 0, 3 },   /* EV_IS_GIWAKU: the spouse / only partner suspects the player (FLG_GIWAKU) */
    { 49, 1, 3 },   /* EV_PROPOSE_DISABLE (IS_WBED == 0): the ring is refused (gift reaction, before ConsumeHeldItem) */
    { 71, 0, 3 },   /* EV_WIFE_MORNING_EVENT: the spouse's morning event (FLG_WIFE_LUNCH_EVENT) */
    { 73, 0, 3 },   /* EV_DATE_APPO: "don't forget our date" (DATE_STATE 1, or a festival date) */
    { 77, 0, 3 },   /* EV_DATE_START: the date starts (map 48, 9:00+, DATE_STATE 2) */
    { 78, 0, 3 },   /* EV_DATE_START_FES: the festival date starts */
    { 79, 0, 3 },   /* EV_DATE_COOKIE_WAIT: a festival date's cookie gift */
    { 81, 0, 3 },   /* EV_DATE_MISS: the partner sulks about a missed date (DATE_SUPPO) */
    { 83, 0, 3 },   /* EV_CONCEPTION_ASK: the spouse asks for a child (REG_WIFE_STATUS 0, 20 days) */
    { 84, 0, 3 },   /* EV_CONCEPTION_EVENT: the pregnancy (REG_WIFE_STATUS 1) */
    { 85, 0, 3 },   /* EV_CHILD_TYPE_SET: the child's sex is set (REG_WIFE_STATUS 2) */
    { 86, 0, 3 },   /* EV_CHILD_BIRTH: the birth (REG_CHILD_NUM 0 -> the child record) */
    { 88, 0, 3 },   /* EV_CHILD_BIRTHDAY: the spouse's talk on the child's birthday */
    { 89, 0, 3 },   /* EV_CHILD_ME_BIRTHDAY: the child's own birthday talk */
    { 90, 0, 3 },   /* EV_IS_MARRIGE_TODAY: the wedding anniversary (FLG_MARRIGE_DAY_TALK) */
};

/* 1 and *value = the guest's answer when (id, at) is one of the rules, else 0 (the game's own answer) */
static int rel_em_guest(int id, int at, int *value)
{
    int i;
    for (i = 0; i < (int)(sizeof k_relEm / sizeof k_relEm[0]); i++)
        if (k_relEm[i].id == id && (k_relEm[i].at & at)) { *value = k_relEm[i].guest; return 1; }
    return 0;
}

/* ---- game flags a guest's scene never writes ----
 * (bit offset, width) of the zone-1 fields (emdeb.bin names) that hold the host's spouse, dating,
 * confession, date appointment and child state. Scripts write them with EVAL through the scene host's
 * write_game_flag (SceneState_WriteGameFlagField +0x1F4350 -> GameFlags_WritePackedBits +0x241290). */
typedef struct { uint16_t off; uint8_t width; } RelVar;
static const RelVar k_relVars[] = {
    {  198, 5 },   /* REG_WIFE_ID (0xC6: the spouse's char id) */
    {  220, 3 },   /* REG_CHILD_NUM */
    {  254, 5 },   /* REG_CHILD_ID (0xFE) */
    {  277, 2 },   /* REG_MARRIGE_SEASON */
    {  279, 5 },   /* REG_MARRIGE_DAY */
    {  284, 1 },   /* FLG_CHILD_A_STATUS */
    {  295, 2 },   /* REG_WIFE_STATUS (0 married, 1 expecting, 2 child sex set) */
    {  297, 6 },   /* REG_WIFE_DAYS */
    {  305, 3 },   /* REG_WIFE_CHILD_TALK */
    {  768, 1 },   /* FLG_GIWAKU (op 275 clears it when a dating starts) */
    { 1488, 3 }, { 1491, 3 }, { 1494, 3 }, { 1497, 3 }, { 1500, 3 }, { 1503, 3 }, { 1506, 3 },
    { 1509, 3 }, { 1512, 3 }, { 1515, 3 }, { 1518, 3 }, { 1521, 3 }, { 1524, 3 }, { 1527, 3 },
    { 1530, 3 }, { 1533, 3 }, { 1536, 3 }, { 1539, 3 }, { 1542, 3 }, { 1545, 3 }, { 1548, 3 },
    { 1551, 3 }, { 1554, 3 },   /* REG_<name>_DATE_SUPPO x 23 (Viznar .. Syelza, child M / W): missed dates */
    { 1557, 5 },   /* REG_DATE_APPO_HOUR */
    { 1562, 6 },   /* REG_DATE_APPO_MINUTE */
    { 1568, 9 },   /* REG_DATE_COUNT (0x620, read by op 281 for the first date's bonus) */
    { 1578, 9 },   /* REG_DATE_MAP (the date appointment's place) */
    { 1587, 1 },   /* FLG_DATE_FES_NOW */
    { 1588, 9 },   /* REG_DATE_FES_END_NPC */
    { 1597, 1 },   /* FLG_KOKUHAKU_NOW (a confession date is set up) */
    { 1673, 1 }, { 1712, 1 }, { 1794, 1 }, { 1833, 1 }, { 1912, 1 }, { 1951, 1 },
    { 1992, 1 }, { 2075, 1 }, { 2153, 1 }, { 2231, 1 }, { 2310, 1 }, { 2432, 1 },
                   /* FLG_KOKUHAKU_<candidate> x 12 (Viznar, Clorica, Forte, Keel, Marguerite, Dylas, Arthur,
                      Xiao Pai, Amber, Doug, Dolce, Leon): one confession try per friendship level */
    { 1685, 2 },   /* REG_WIFE_26_CHECK */
    { 1697, 4 }, { 1734, 4 }, { 1814, 4 }, { 1854, 4 }, { 1934, 4 }, { 1974, 4 },
    { 2014, 4 }, { 2094, 4 }, { 2174, 4 }, { 2254, 4 }, { 2326, 4 }, { 2455, 4 },
                   /* REG_DATE_COUNT_<candidate> x 11 and REG_LEON_DATE_CNT */
};

/* 1 when the field (off, width) overlaps one of k_relVars */
static int rel_var_guarded(uint32_t off, uint32_t width)
{
    int i;
    if (!width) return 0;
    for (i = 0; i < (int)(sizeof k_relVars / sizeof k_relVars[0]); i++)
        if (off < (uint32_t)k_relVars[i].off + k_relVars[i].width && k_relVars[i].off < off + width) return 1;
    return 0;
}

/* ---- the host's town events ----
 * Town-event slot i = em.bin entry 166 + i = primary bank 48 + i (docs/50). Entries 225..261 (banks
 * 107..143) are the marriage ones: EV_SUBEV_MRG_<candidate> (107..118: the wedding event; its scene
 * runs op 620 MarkSpouseCleared +0x21CF80 -> Marriage_FinalizeOnceAndBroadcastWedding +0x228E60, the
 * marriage itself), EV_SUBEV_MRG_1..11 / DUM1..2 (119..131: married life, the child) and
 * EV_SUBEV_<spouse>_JUST_MARRIED (132..143, the newlywed events). events.c gives them to the host only. */
#define REL_TOWN_FIRST   107
#define REL_TOWN_LAST    143
static int rel_hosts_town_bank(int bank) { return bank >= REL_TOWN_FIRST && bank <= REL_TOWN_LAST; }

/* ---- the villagers' invite menu (rf3.mc type 46 InviteMenuTalk) ----
 * Every villager bank that has one (29 in the shipped rf3.mc: the 23 villagers, the children's banks
 * 22 / 23, travellers) starts it as "CALL <body>; RET"; the body sets the five rows' visibility with
 * op 612 SetChoiceVisibleBit(0..5) and shows one PROMPT_CHOICE (0xFFF4) of 5 rows:
 *   0 "Call to the Castle." (a festival date)    1 "Let's go on an adventure!" (the party)
 *   2 "Let's go on a date."                        3 "I love you!" (the confession)
 *   4 "It's nothing."
 * A guest in the host's world gets rows 0, 2 and 3 hidden. */
#define REL_INVITE_TYPE   46
#define REL_INVITE_ROWS   5
#define REL_INVITE_HIDE   ((1u << 0) | (1u << 2) | (1u << 3))

#define REL_OP_CALL       0xFFFE
#define REL_OP_CHOICE     0xFFF4   /* PROMPT_CHOICE (cancel = the last row) */
#define REL_OP_CHOICE_F   0xFFF5   /* PROMPT_CHOICE_FORCED */

static uint32_t rel_rd16(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }

/* the event pc of the first entry of `type` in a loaded bank (type table: u16 count, u16 list offset at
 * 4*type; an entry: u16 key count, u16 pc, keys), -1 when there is none */
static int32_t rel_type_entry_pc(const uint8_t *buf, uint32_t size, uint32_t typeSlots, uint32_t type)
{
    uint32_t list;
    if (!buf || type >= typeSlots || 4 * type + 4 > size) return -1;
    if (!rel_rd16(buf + 4 * type)) return -1;
    list = rel_rd16(buf + 4 * type + 2);
    if (list + 4 > size) return -1;
    return (int32_t)rel_rd16(buf + list + 2);
}

/* From pc (the statement after a SetChoiceVisibleBit), skip action statements (op < 0xFFF0, 2*argc + 4
 * bytes) and CALLs (4 bytes) to the next menu: its row count | 0x10000 for PROMPT_CHOICE, its row count
 * for PROMPT_CHOICE_FORCED; -1 when anything else comes first (or nothing within 24 statements). */
static int32_t rel_next_choice(const uint8_t *buf, uint32_t size, uint32_t pc)
{
    int i;
    for (i = 0; i < 24; i++) {
        uint32_t op;
        if (pc + 4 > size) return -1;
        op = rel_rd16(buf + pc);
        if (op < 0xFFF0) { pc += 2 * (rel_rd16(buf + pc + 2) + 2); continue; }
        if (op == REL_OP_CALL) { pc += 4; continue; }
        if (op == REL_OP_CHOICE) return (int32_t)(rel_rd16(buf + pc + 2) | 0x10000);
        if (op == REL_OP_CHOICE_F) return (int32_t)rel_rd16(buf + pc + 2);
        return -1;
    }
    return -1;
}

/* 1 when a SetChoiceVisibleBit whose next statement is at pc, run in a frame whose return pc is retPc,
 * sets up the invite menu of this bank: the bank's type-46 entry is a CALL, the frame is that CALL's
 * (return pc = entry + 4), and the next menu is a 5-row PROMPT_CHOICE */
static int rel_is_invite_menu(const uint8_t *buf, uint32_t size, uint32_t typeSlots, uint32_t pc, uint32_t retPc)
{
    int32_t e = rel_type_entry_pc(buf, size, typeSlots, REL_INVITE_TYPE);
    if (e < 0 || (uint32_t)e + 4 > size || rel_rd16(buf + e) != REL_OP_CALL) return 0;
    if (retPc != (uint32_t)e + 4) return 0;
    return rel_next_choice(buf, size, pc) == (0x10000 | REL_INVITE_ROWS);
}

/* ---- the daily travellers (Town_BuildDailyGuestNpcRoster +0x23ACD0) ----
 * The roster object (g_currentEventParticipantNpcList_8u16 +0xE9E3B0, 244 B, region guest_roster):
 *   +1  u8  count of ids
 *   +2  u16 flags: 1 = make the records from the list (load, boot), 2 = built today, 4 = a new day
 *           (Day_OnAdvance +0x85A99; the next map entry clears 2 and 4 and the build rolls a new list)
 *   +4  u16 ids[8]: today's travellers (chars 24..47) and the companions among them
 *   +0x34 g_guestNpcStateTable (+0xE9E3E4): 8 B per char 24..47, +1 kind and +2 spot (rolled with the
 *         list, read when the record is made), +4 friendship
 * The build destroys the traveller records it does not keep (record +20 |= 4, table entry NULL; kept:
 * a companion, actor +16 bit 0x200, and the forced Barrett / Raven / Trupin 24..26, which it also lists)
 * and queues the listed ids in g_NpcChildIdLookup (+0xE9C480, u16[8]); the schedule manager's tick
 * (Children_TickSpawnPendingChildNpcsIfAny +0x230E30, every frame) makes a record for each queued id
 * whose table entry is NULL. A guest keeps the host's list and makes its records match it. */
#define REL_ROSTER_SIZE    244
#define REL_ROSTER_COUNT   1
#define REL_ROSTER_FLAGS   2
#define REL_ROSTER_IDS     4
#define REL_ROSTER_STATE   0x34
#define REL_TRAV_FIRST     24
#define REL_TRAV_N         24
#define REL_TRAV_FORCED_LAST 26
typedef struct { uint8_t count; uint16_t ids[8]; uint8_t kind[REL_TRAV_N], spot[REL_TRAV_N]; } RelRosterSig;

static int rel_sig_listed(const RelRosterSig *s, int c)
{
    int i;
    for (i = 0; i < s->count; i++) if (s->ids[i] == c) return 1;
    return 0;
}
/* what the records of the travellers are made from: the ids and, for each listed traveller, its rolled
 * kind and spot */
static void rel_roster_sig(const uint8_t *ro, RelRosterSig *s)
{
    RelRosterSig zero = { 0 };
    int i, n = ro[REL_ROSTER_COUNT] > 8 ? 8 : ro[REL_ROSTER_COUNT];
    *s = zero;
    s->count = (uint8_t)n;
    for (i = 0; i < n; i++) s->ids[i] = (uint16_t)rel_rd16(ro + REL_ROSTER_IDS + 2 * i);
    for (i = 0; i < REL_TRAV_N; i++)
        if (rel_sig_listed(s, REL_TRAV_FIRST + i)) {
            s->kind[i] = ro[REL_ROSTER_STATE + 8 * i + 1];
            s->spot[i] = ro[REL_ROSTER_STATE + 8 * i + 2];
        }
}
static int rel_sig_same(const RelRosterSig *a, const RelRosterSig *b)
{
    int i;
    if (a->count != b->count) return 0;
    for (i = 0; i < a->count; i++) if (a->ids[i] != b->ids[i]) return 0;
    for (i = 0; i < REL_TRAV_N; i++) if (a->kind[i] != b->kind[i] || a->spot[i] != b->spot[i]) return 0;
    return 1;
}
/* The traveller records (have[i] = char 24 + i has one; keep[i] = it must stay: a companion, or held
 * for a talk) against the list cur; built = the list they were last made from (NULL: unknown). 1 when
 * they must be remade: a listed traveller without a record, a record nobody listed, or a new list. Then
 * drop[i] = destroy that record (the game's build rule: everything but the kept ones and a listed 24..26;
 * the listed ones are made again from the list). */
static int rel_roster_plan(const RelRosterSig *cur, const RelRosterSig *built, const uint8_t *have,
                           const uint8_t *keep, uint8_t *drop)
{
    int i, need = built && !rel_sig_same(cur, built);
    for (i = 0; i < REL_TRAV_N; i++) {
        int listed = rel_sig_listed(cur, REL_TRAV_FIRST + i);
        drop[i] = 0;
        if (listed && !have[i]) need = 1;
        if (have[i] && !keep[i] && !listed) need = 1;
    }
    if (!need) return 0;
    for (i = 0; i < REL_TRAV_N; i++)
        drop[i] = (uint8_t)(have[i] && !keep[i]
                            && !(rel_sig_listed(cur, REL_TRAV_FIRST + i) && REL_TRAV_FIRST + i <= REL_TRAV_FORCED_LAST));
    return 1;
}

/* ---- per-player and host-only villager talks ----
 * FLG_DATE_DISABLE (bit 1039): "no date now" (dungeon map scenes set it, global bank 1120 clears it).
 * Every villager bank reads it only inside its "can we date today" helper (the dating partner or spouse,
 * no appointment, date state 0), which gates the festival-eve invite (type 26), the invite menu's date
 * rows (types 45 / 46) and the date answer; a guest reads it as set in the villager banks.
 * FLG_PLAYER_BIRTH_TALK_START + char (bits 566..589): set on the player's birthday by
 * Day_OnAdvance_EventChecks (+0x1F0C00, at +0x1F0E38, from REG_PLAYER_BIRTH_SEASON / _DAY: the host's player), consumed
 * by the query EMQ_CURRENT_BIRTH_TALK_IS_ENABLE (EV_PLAYER_BIRTH 69: the birthday talk and present) and
 * read by the greeting voice; a guest reads them as clear. */
#define REL_GF_DATE_DISABLE      1039
#define REL_GF_BIRTH_TALK_FIRST  566
#define REL_GF_BIRTH_TALK_LAST   589
static int rel_birth_talk_bit(uint32_t bit, int width)
{
    return width == 1 && bit >= REL_GF_BIRTH_TALK_FIRST && bit <= REL_GF_BIRTH_TALK_LAST;
}
