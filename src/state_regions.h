/* The shared-world catalogue: every region of RF4S.exe memory that must agree between the
 * players. Built from the save serializer: rf3BackupSaveDataBuild (+0x7D6F0) reads every live
 * source listed here, rf3BackupLoadDataApply (+0x7F770), Save_DeserializeInventory (+0x7F1E0)
 * and MonsterFarm_RestoreFromSaveData (+0x1E2F10) write them back, and
 * rf3BackupContinueJustInit (+0x81010) restores the "persisted in place" save-buffer fields.
 * The full catalogue (shared, per-player, ephemeral, with evidence) is DESIGN.md section 5.
 *
 * All addresses are RVAs from the RF4S.exe image base. "file +0xNNNN" is the offset of the
 * matching field in rf4_sNN.sav (the live save buffer g_slotSave_checksum +0xE728F8 = file +0).
 * Rows whose base is a save-buffer address (+0xE728F8..+0xE94CA0) are fields the game keeps
 * live in the save buffer itself ("persisted in place"); the serializer does not rebuild them.
 *
 * Row: { name, base_rva, deref, rule, width, flags, ptr_off, ptr_count, ptr_stride,
 *        offset, size, count, stride }   (see ss_region_t in state_sync.h)
 *
 * Rule summary: SS_HOST_WINS (default), SS_BITS (bit-level merge; handles clears, so it is
 * used for every bitset, including ones the game clears daily), SS_SUM (counters spent and
 * earned concurrently), SS_MAX (monotonic records), SS_MAX_LEX (the clock), SSF_HOST_ONLY
 * (decided by the host's daily roll: weather, daily seed, gossip topic, request NPC). */
#pragma once
#include "state_sync.h"

#define SSR_DIRECT(nm, rva, sz, rule, w, fl) \
    { nm, rva, 0, rule, w, fl, 0, 1, 0, 0, sz, 1, 0 }
#define SSR_PTR(nm, rva, off, sz, rule, w, fl) \
    { nm, rva, 1, rule, w, fl, 0, 1, 0, off, sz, 1, 0 }
#define SSR_PTR2(nm, rva, poff, pcount, pstride, off, sz, cnt, strd, rule, w, fl) \
    { nm, rva, 2, rule, w, fl, poff, pcount, pstride, off, sz, cnt, strd }

/* item-container pages: *g_itemDatabase (+0xE6EED0) + page_off -> InventoryPageHeader_t
 * (24 B: +0 slots ptr = header+24, +8 u16 slot count, fixed at capacity by
 * ItemDatabase_AllocateAndInit +0x3FBE0), then 48-byte slots at header+24; the slot's first
 * 28 bytes are the Save_Item_t, +28 slot flags (container tag), +32 page back-pointer
 * (heap, never synced). Save_DeserializeInventory copies exactly the 28 bytes at
 * header + 24 + 48*k. SSF_ITEMS: a received slot holding an id >= 0x454 is refused (state_sync.c). */
#define SSR_ITEMPAGE(nm, page_off, slots) \
    SSR_PTR2(nm, 0xE6EED0, page_off, 1, 0, 24, 28, slots, 48, SS_HOST_WINS, 0, SSF_ITEMS)

/* villager record field: *(g_gameGlobalsSlotTable.entries[0] (+0xE9C490) + 8*char_id) ->
 * NpcFriendshipEntry_t (272 B), char_id 1..23 (pointer array starts at table +8). */
#define SSR_VILLAGER(nm, off, sz, rule) \
    SSR_PTR2(nm, 0xE9C490, 8, 23, 8, off, sz, 1, 0, rule, 0, 0)

/* monster_table: the bytes of each 36-byte record that are this PC's own (DESIGN.md section 5,
 * "Per-PC bits"). Written on every PC by its own barn roster and barn actors, never by a player:
 *   +22..+23 current location code (FarmMonster_AdvanceLocationCodeWaypoint via
 *            FarmMonster_WalkBarnWaypointsTowardField +0x17FB50)
 *   +26..+29 x / y (MonsterFarm_TickMonsterSlot +0x1E4A10 copies the barn actor's position)
 *   +32 0x70 farm-work state, 0x10 phase marker (FarmMonster_TickFarmWorkStateMachine +0x17F8F0)
 *   +32 0x80 an actor of it exists here (FarmMonsterMng_Tick +0x1E4540 / TickMonsterSlot)
 *   +34 0x01 (= flags 0x10000) "out working today" (the same state machine)
 *   +33 0x01 (= flags 0x100) "in a party": each PC runs its own party; shared, a guest sending back
 *         a monster cleared the host's record under the host's live companion (its send-back crashed)
 *   +33 0x08 (= flags 0x800) "spawn as a companion": FarmMonsterMng_Tick (+0x1E4540) on every PC that
 *         sees it spawns the monster and puts it into ITS party (Companion_AddOrSyncWithMarriageTrigger),
 *         so the host's companions joined every guest's party while it was shared
 *   +34 0x10 (= flags 0x100000) "spawn at the saved x/y" (read and cleared with 0x800)
 * The rest (+0 name, +20 species, +21 home room, +24 affinity, 0x200/0x400 work orders,
 * 0x1000 used, 0x20000 seeded, 0x40000 plant) stays shared. */
static const uint8_t k_monsterTableOwn[36] = {
    [22] = 0xFF, [23] = 0xFF, [26] = 0xFF, [27] = 0xFF, [28] = 0xFF, [29] = 0xFF,
    [32] = 0xF0, [33] = 0x09, [34] = 0x11,
};
/* rf4_sys.sav fields live at +0xE704A0 (the system save buffer; Save_UserSlot_Init writes the whole
 * buffer to rf4_sys.sav at every slot save). Region sys_flags = sys +0x10..+0x23:
 *   +0x10 g_saveConfigFlags: shared bits 0..5 (game cleared - gates Extra Orders, married once,
 *         marriage kind, script bits 4/5) and 9 (all spouses unlocked); per-PC bit 6 (save bank
 *         select), bit 10 (voice language) and the unused bits
 *   +0x14/+0x16 current slot per bank: per PC (this PC's save menu)
 *   +0x18 script system flags 0..26: per PC (no writer in the exe)
 *   +0x1C spouse-cleared bits (Script_VMOp_MarkSpouseCleared): shared
 *   +0x20 NPC presence bits (ScriptVMOp275): shared
 * The host's next slot save writes them into its rf4_sys.sav. */
static const uint8_t k_sysFlagsOwn[20] = {
    0xC0, 0xFD, 0xFF, 0xFF,   /* config flags: bits 0..5 and 9 shared */
    0xFF, 0xFF, 0xFF, 0xFF,   /* current slot words */
    0xFF, 0xFF, 0xFF, 0xFF,   /* script flags 0..26 */
    0, 0, 0, 0,               /* spouse cleared */
    0, 0, 0, 0,               /* NPC presence */
};

/* g_globalGameStateFlags (+0xE94F6C, u32): only the difficulty bits are shared. Script_VMOp_SetDifficultyMode
 * (op 621, +0x21CFF0; Forte's dialog and the castle basement) writes 0x4000 Easy / 0x8000 Hard (neither =
 * Normal); Hell is Hard plus game flag 3005 (region game_flags, shared already). Readers: monster bonus
 * levels (Monster_GetHardModeBonusLevelTierByCharId), level-up gains (Actor_AdvanceLevelByDays), status
 * damage that can kill, Easy's faint rule; Save_UserSlot_Init saves them in the slot header. Every other
 * bit of the word is this PC's own state (fades, menus, arrival, title mode). */
static const uint8_t k_gsfOwn[4] = { 0xFF, 0x3F, 0xFF, 0xFF };

/* GameFlags bits that are this PC's own (byte = bit >> 3, mask = 1 << (bit & 7); GameFlags_ReadField
 * +0x1D74B0 reads bit n from dword n >> 5, bit n & 31):
 *   zone-2 flag 99 (bit 4195): the fight barriers (see the region below);
 *   REG_FES_2ND / REG_FES_3RD (bits 1105..1114) and FLG_FES_ENTRY / REG_FES_WORK / _U6 / _U9 /
 *   REG_FES_1ST (1201..1230): a festival entry's own result and work registers. Each player runs its
 *   own contest (events.c festival lobby): the contest writes the placings at its end
 *   (SceneEvent_TickLifecycleStateMachine +0x1DC540 state 4: packed 17610/17489/17494), and the results
 *   scene (map bank 48, type 25) reads REG_FES_1ST..3RD again to pick the prize (GiveRewardItems); the
 *   quiz counts its questions in REG_FES_WORK, Volkanon's entry talk (bank 3 type 4) stores the
 *   submitted crop / dish / weapon there for the judging scene, and a fishing tournament counts the
 *   catches of an entered player (FLG_FES_ENTRY, global bank type 9). Shared, another player's result,
 *   entry or catch arriving in between picked this player's prize. */
static const uint8_t k_gameFlagsOwn[832] = {
    [41]  = 0x40,                                            /* FLG_QUEST_GEN_STOP (bit 334; scenefights) */
    [130] = 0x12,                                            /* FLG_DATE_EVENT_EXEC 1041, FLG_BOSS_BATTLE_NOW 1044 (lefts-world) */
    [138] = 0xFE, [139] = 0x07,                              /* REG_FES_2ND, REG_FES_3RD */
    [150] = 0xFE, [151] = 0xFF, [152] = 0xFF, [153] = 0x7F,  /* FLG_FES_ENTRY, REG_FES_WORK, _U6, _U9, REG_FES_1ST */
    /* festivals task: each villager's festival present (FLG_VIZNAR_FES_PRESENT .. FLG_CHILD_W_FES_PRESENT, bits
     * 1233..1255; not REG_FES_STATUS 1231..1232) and the festival group talk (FLG_FES_GROUP_TALK_HERO/HEROINE,
     * 1270..1271, cleared on every map entry): once per player, not once per world (DESIGN.md section 13) */
    [154] = 0xFE, [155] = 0xFF, [156] = 0xFF,                /* FLG_*_FES_PRESENT */
    [158] = 0xC0,                                            /* FLG_FES_GROUP_TALK_HERO, _HEROINE */
    /* lefts-npc 2026-10-21: REG_LOVE_TALK_<name> x 22 (2 bits each, 1687 Viznar .. 2528 child): how many of
     * the villager's three friendship-milestone talks (em.bin EV_LOVE_TALK_* 141..162, "LOVE_<name> >= 100 /
     * 1000 / 10000 AND REG_LOVE_TALK_<name> == 0 / 1 / 2") this player has seen; the talk only plays lines
     * and adds 1 (checked on all 22 type-45 entries of the shipped rf3.mc). Shared, the first talker used
     * each milestone up for everyone; now once per player (a guest starts from the host's save) */
    [210] = 0x80, [211] = 0x01, [216] = 0x03, [220] = 0xC0, [226] = 0x03, [230] = 0xC0, [235] = 0xC0,
    [240] = 0xC0, [245] = 0xC0, [250] = 0xC0, [255] = 0xC0, [260] = 0xC0, [265] = 0xC0, [270] = 0xC0,
    [275] = 0xC0, [280] = 0xC0, [285] = 0xC0, [290] = 0x0C, [296] = 0x03, [301] = 0x03, [305] = 0x80,
    [306] = 0x01, [311] = 0x0C, [316] = 0x03,
    [209] = 0x10,                                            /* FLG_SUBEV_ALL_DEEAT 1676 (lefts-world) */
    /* sceneresults 2026-10-21: REG_SKILL_TALK_<name> x 28 (3 bits each, bits 906..989: VIZNAR .. SYELZA, the _B ones
     * a villager's second skill): how many of the villager's four skill-milestone talks this player has seen.
     * em.bin EV_SKILL_<name> (entries 91..118, the type 44 ConditionTalk44 talks) is "SKILL_x >= 10 / 35 / 50 / 99
     * AND REG_SKILL_TALK_<name> == 0 / 1 / 2 / 3", SKILL_x being the talking player's own skill level; the
     * talk adds 1, applies that many friendship points and plays the tier's lines (all 28 type-44 scenes of the
     * shipped rf3.mc). Shared, the first player to reach a level used the villager's talk up for everyone, and
     * the next player's milestone talk never came (as REG_LOVE_TALK_* before task hearts) */
    [113] = 0xFC, [114] = 0xFF, [115] = 0xFF, [116] = 0xFF, [117] = 0xFF, [118] = 0xFF, [119] = 0xFF, [120] = 0xFF,
    [121] = 0xFF, [122] = 0xFF, [123] = 0x3F,
    [524] = 0x08,                                            /* zone-2 flag 99 */
    [556] = 0xF3, [557] = 0x03,                              /* zone-2 flags 352, 353, 356..361 (worldobj: hold-down switches) */
};

/* sceneresults 2026-10-21: the multi-bit fields of region game_flags (REG_ numbers), merged as one number
 * each instead of bit by bit. Every multi-bit variable of the game's own variable table (emdeb.bin, 395 with
 * a width of 2..10 over bits 0..3016; no two overlap, and every packed var the shipped rf3.mc reads or
 * writes, off | (width - 1) << 12, names one of them exactly), less the 56 that are this PC's own bits
 * (k_gameFlagsOwn: REG_LOVE_TALK_*, REG_SKILL_TALK_*, the festival registers). Per bit, two values written
 * in one delta window gave a third that nobody wrote (story progress 10 on one PC and 12 on the other
 * became 14 on both) and two counter increments lost one or mixed (3 + 1 and 3 + 2 gave 4).
 *   SS_FIELD_MAX:   REG_MAIN_SCENARIO (bits 0..8): op 651 Script_VMOp_AdvanceStoryProgressMax (+0x21DB10)
 *                   only raises it; the scripts that store it outright are the newlywed banks 132..143 (511)
 *                   and the debug rooms (tail banks 4 / 44).
 *   SS_FIELD_SUM:   counters of player actions that the talks add to / take from (EVAL +=, -=): Porcoline's
 *                   bread stock REG_RECIPE_BREAD_NUM (set each morning by bank 1120, -1 per loaf sold), the bath
 *                   counters, FLG_RECIPE_PAN_SELLOUT_NUM, REG_HOTCAKE_COOK / REG_ICECREAM_COOK, REG_AKIKAN_BADO.
 *   SS_FIELD_VALUE: every other field (state machines, ids, dates, counters of once-a-day events such as
 *                   REG_DAY_COUNT_CHECK, which a second PC must not count twice). */
static const ss_field_t k_gameFlagsFields[] = {
    { 0, 9, SS_FIELD_MAX },  /* REG_MAIN_SCENARIO */
    { 9, 5, SS_FIELD_VALUE }, { 14, 5, SS_FIELD_VALUE }, { 29, 2, SS_FIELD_VALUE }, { 65, 2, SS_FIELD_VALUE },
    { 142, 2, SS_FIELD_VALUE }, { 144, 9, SS_FIELD_VALUE }, { 153, 9, SS_FIELD_VALUE }, { 162, 9, SS_FIELD_VALUE },
    { 171, 9, SS_FIELD_VALUE }, { 180, 9, SS_FIELD_VALUE }, { 189, 9, SS_FIELD_VALUE }, { 198, 5, SS_FIELD_VALUE },
    { 204, 9, SS_FIELD_SUM },  /* REG_RECIPE_BREAD_NUM */
    { 213, 2, SS_FIELD_VALUE }, { 215, 5, SS_FIELD_VALUE }, { 220, 3, SS_FIELD_VALUE }, { 223, 2, SS_FIELD_VALUE },
    { 225, 5, SS_FIELD_VALUE }, { 230, 2, SS_FIELD_VALUE }, { 232, 5, SS_FIELD_VALUE }, { 237, 2, SS_FIELD_VALUE },
    { 239, 5, SS_FIELD_VALUE },
    { 245, 9, SS_FIELD_SUM },  /* REG_BATH_COUNT */
    { 254, 5, SS_FIELD_VALUE }, { 259, 9, SS_FIELD_VALUE }, { 270, 5, SS_FIELD_VALUE }, { 277, 2, SS_FIELD_VALUE },
    { 279, 5, SS_FIELD_VALUE }, { 295, 2, SS_FIELD_VALUE }, { 297, 6, SS_FIELD_VALUE }, { 305, 3, SS_FIELD_VALUE },
    { 323, 9, SS_FIELD_VALUE }, { 343, 2, SS_FIELD_VALUE }, { 345, 2, SS_FIELD_VALUE }, { 347, 2, SS_FIELD_VALUE },
    { 349, 2, SS_FIELD_VALUE }, { 351, 4, SS_FIELD_VALUE }, { 355, 4, SS_FIELD_VALUE }, { 359, 4, SS_FIELD_VALUE },
    { 363, 4, SS_FIELD_VALUE }, { 367, 8, SS_FIELD_VALUE }, { 375, 8, SS_FIELD_VALUE }, { 383, 8, SS_FIELD_VALUE },
    { 391, 8, SS_FIELD_VALUE }, { 426, 2, SS_FIELD_VALUE }, { 428, 2, SS_FIELD_VALUE }, { 430, 2, SS_FIELD_VALUE },
    { 432, 2, SS_FIELD_VALUE }, { 434, 4, SS_FIELD_VALUE }, { 438, 4, SS_FIELD_VALUE }, { 442, 4, SS_FIELD_VALUE },
    { 446, 4, SS_FIELD_VALUE }, { 450, 8, SS_FIELD_VALUE }, { 458, 8, SS_FIELD_VALUE }, { 466, 8, SS_FIELD_VALUE },
    { 474, 8, SS_FIELD_VALUE }, { 483, 9, SS_FIELD_VALUE }, { 492, 5, SS_FIELD_VALUE }, { 497, 5, SS_FIELD_VALUE },
    { 502, 5, SS_FIELD_VALUE }, { 507, 5, SS_FIELD_VALUE }, { 512, 5, SS_FIELD_VALUE }, { 517, 5, SS_FIELD_VALUE },
    { 522, 5, SS_FIELD_VALUE }, { 527, 5, SS_FIELD_VALUE }, { 532, 5, SS_FIELD_VALUE }, { 537, 5, SS_FIELD_VALUE },
    { 614, 5, SS_FIELD_VALUE }, { 619, 5, SS_FIELD_VALUE }, { 624, 5, SS_FIELD_VALUE }, { 629, 5, SS_FIELD_VALUE },
    { 634, 5, SS_FIELD_VALUE }, { 639, 5, SS_FIELD_VALUE }, { 644, 5, SS_FIELD_VALUE }, { 649, 5, SS_FIELD_VALUE },
    { 654, 5, SS_FIELD_VALUE }, { 659, 5, SS_FIELD_VALUE }, { 664, 5, SS_FIELD_VALUE }, { 669, 5, SS_FIELD_VALUE },
    { 674, 5, SS_FIELD_VALUE }, { 679, 5, SS_FIELD_VALUE }, { 684, 5, SS_FIELD_VALUE }, { 689, 5, SS_FIELD_VALUE },
    { 694, 5, SS_FIELD_VALUE }, { 699, 5, SS_FIELD_VALUE }, { 704, 5, SS_FIELD_VALUE }, { 709, 5, SS_FIELD_VALUE },
    { 714, 5, SS_FIELD_VALUE }, { 719, 5, SS_FIELD_VALUE }, { 724, 5, SS_FIELD_VALUE }, { 776, 2, SS_FIELD_VALUE },
    { 778, 2, SS_FIELD_VALUE }, { 780, 2, SS_FIELD_VALUE }, { 782, 2, SS_FIELD_VALUE }, { 784, 2, SS_FIELD_VALUE },
    { 786, 2, SS_FIELD_VALUE }, { 788, 2, SS_FIELD_VALUE }, { 790, 2, SS_FIELD_VALUE }, { 792, 2, SS_FIELD_VALUE },
    { 794, 2, SS_FIELD_VALUE }, { 796, 2, SS_FIELD_VALUE }, { 798, 2, SS_FIELD_VALUE }, { 800, 2, SS_FIELD_VALUE },
    { 802, 2, SS_FIELD_VALUE }, { 804, 2, SS_FIELD_VALUE }, { 806, 2, SS_FIELD_VALUE }, { 808, 2, SS_FIELD_VALUE },
    { 815, 3, SS_FIELD_VALUE }, { 818, 3, SS_FIELD_VALUE }, { 821, 3, SS_FIELD_VALUE }, { 824, 3, SS_FIELD_VALUE },
    { 827, 3, SS_FIELD_VALUE }, { 830, 3, SS_FIELD_VALUE }, { 833, 3, SS_FIELD_VALUE }, { 836, 3, SS_FIELD_VALUE },
    { 839, 3, SS_FIELD_VALUE }, { 842, 3, SS_FIELD_VALUE }, { 845, 3, SS_FIELD_VALUE }, { 852, 9, SS_FIELD_VALUE },
    { 886, 4, SS_FIELD_VALUE }, { 890, 4, SS_FIELD_VALUE }, { 894, 4, SS_FIELD_VALUE }, { 898, 4, SS_FIELD_VALUE },
    { 990, 2, SS_FIELD_VALUE }, { 992, 3, SS_FIELD_VALUE }, { 995, 3, SS_FIELD_VALUE }, { 998, 2, SS_FIELD_VALUE },
    { 1000, 2, SS_FIELD_VALUE }, { 1002, 2, SS_FIELD_VALUE }, { 1004, 2, SS_FIELD_VALUE },
    { 1006, 2, SS_FIELD_VALUE }, { 1008, 2, SS_FIELD_VALUE }, { 1010, 3, SS_FIELD_VALUE },
    { 1013, 3, SS_FIELD_VALUE }, { 1047, 4, SS_FIELD_VALUE },
    { 1090, 3, SS_FIELD_SUM },  /* FLG_RECIPE_PAN_SELLOUT_NUM */
    { 1101, 3, SS_FIELD_SUM },  /* FLG_BATH_FREE_TIME */
    { 1121, 5, SS_FIELD_VALUE }, { 1126, 5, SS_FIELD_VALUE }, { 1138, 5, SS_FIELD_VALUE },
    { 1177, 5, SS_FIELD_VALUE }, { 1183, 5, SS_FIELD_VALUE }, { 1188, 8, SS_FIELD_VALUE },
    { 1196, 5, SS_FIELD_VALUE }, { 1231, 2, SS_FIELD_VALUE }, { 1267, 3, SS_FIELD_VALUE },
    { 1488, 3, SS_FIELD_VALUE }, { 1491, 3, SS_FIELD_VALUE }, { 1494, 3, SS_FIELD_VALUE },
    { 1497, 3, SS_FIELD_VALUE }, { 1500, 3, SS_FIELD_VALUE }, { 1503, 3, SS_FIELD_VALUE },
    { 1506, 3, SS_FIELD_VALUE }, { 1509, 3, SS_FIELD_VALUE }, { 1512, 3, SS_FIELD_VALUE },
    { 1515, 3, SS_FIELD_VALUE }, { 1518, 3, SS_FIELD_VALUE }, { 1521, 3, SS_FIELD_VALUE },
    { 1524, 3, SS_FIELD_VALUE }, { 1527, 3, SS_FIELD_VALUE }, { 1530, 3, SS_FIELD_VALUE },
    { 1533, 3, SS_FIELD_VALUE }, { 1536, 3, SS_FIELD_VALUE }, { 1539, 3, SS_FIELD_VALUE },
    { 1542, 3, SS_FIELD_VALUE }, { 1545, 3, SS_FIELD_VALUE }, { 1548, 3, SS_FIELD_VALUE },
    { 1551, 3, SS_FIELD_VALUE }, { 1554, 3, SS_FIELD_VALUE }, { 1557, 5, SS_FIELD_VALUE },
    { 1562, 6, SS_FIELD_VALUE }, { 1568, 9, SS_FIELD_VALUE }, { 1578, 9, SS_FIELD_VALUE },
    { 1588, 9, SS_FIELD_VALUE }, { 1685, 2, SS_FIELD_VALUE }, { 1689, 2, SS_FIELD_VALUE },
    { 1691, 2, SS_FIELD_VALUE }, { 1693, 4, SS_FIELD_VALUE }, { 1697, 4, SS_FIELD_VALUE },
    { 1701, 8, SS_FIELD_VALUE }, { 1726, 2, SS_FIELD_VALUE }, { 1730, 2, SS_FIELD_VALUE },
    { 1732, 2, SS_FIELD_VALUE }, { 1734, 4, SS_FIELD_VALUE }, { 1738, 4, SS_FIELD_VALUE },
    { 1742, 8, SS_FIELD_VALUE }, { 1768, 2, SS_FIELD_VALUE }, { 1770, 2, SS_FIELD_VALUE },
    { 1772, 2, SS_FIELD_VALUE }, { 1774, 8, SS_FIELD_VALUE }, { 1782, 8, SS_FIELD_VALUE },
    { 1806, 2, SS_FIELD_VALUE }, { 1810, 2, SS_FIELD_VALUE }, { 1812, 2, SS_FIELD_VALUE },
    { 1814, 4, SS_FIELD_VALUE }, { 1818, 4, SS_FIELD_VALUE }, { 1822, 8, SS_FIELD_VALUE },
    { 1848, 2, SS_FIELD_VALUE }, { 1850, 2, SS_FIELD_VALUE }, { 1852, 2, SS_FIELD_VALUE },
    { 1854, 4, SS_FIELD_VALUE }, { 1858, 4, SS_FIELD_VALUE }, { 1862, 8, SS_FIELD_VALUE },
    { 1888, 2, SS_FIELD_VALUE }, { 1890, 2, SS_FIELD_VALUE }, { 1892, 2, SS_FIELD_VALUE },
    { 1894, 4, SS_FIELD_VALUE }, { 1898, 4, SS_FIELD_VALUE }, { 1902, 8, SS_FIELD_VALUE },
    { 1928, 2, SS_FIELD_VALUE }, { 1930, 2, SS_FIELD_VALUE }, { 1932, 2, SS_FIELD_VALUE },
    { 1934, 4, SS_FIELD_VALUE }, { 1938, 4, SS_FIELD_VALUE }, { 1942, 8, SS_FIELD_VALUE },
    { 1968, 2, SS_FIELD_VALUE }, { 1970, 2, SS_FIELD_VALUE }, { 1972, 2, SS_FIELD_VALUE },
    { 1974, 4, SS_FIELD_VALUE }, { 1978, 4, SS_FIELD_VALUE }, { 1982, 8, SS_FIELD_VALUE },
    { 2008, 2, SS_FIELD_VALUE }, { 2010, 2, SS_FIELD_VALUE }, { 2012, 2, SS_FIELD_VALUE },
    { 2014, 4, SS_FIELD_VALUE }, { 2018, 4, SS_FIELD_VALUE }, { 2022, 8, SS_FIELD_VALUE },
    { 2048, 2, SS_FIELD_VALUE }, { 2050, 2, SS_FIELD_VALUE }, { 2052, 2, SS_FIELD_VALUE },
    { 2054, 4, SS_FIELD_VALUE }, { 2058, 4, SS_FIELD_VALUE }, { 2062, 8, SS_FIELD_VALUE },
    { 2088, 2, SS_FIELD_VALUE }, { 2090, 2, SS_FIELD_VALUE }, { 2092, 2, SS_FIELD_VALUE },
    { 2094, 4, SS_FIELD_VALUE }, { 2098, 4, SS_FIELD_VALUE }, { 2102, 8, SS_FIELD_VALUE },
    { 2128, 2, SS_FIELD_VALUE }, { 2130, 2, SS_FIELD_VALUE }, { 2132, 2, SS_FIELD_VALUE },
    { 2134, 4, SS_FIELD_VALUE }, { 2138, 4, SS_FIELD_VALUE },
    { 2142, 8, SS_FIELD_SUM },  /* REG_BATH_MISS */
    { 2168, 2, SS_FIELD_VALUE }, { 2170, 2, SS_FIELD_VALUE }, { 2172, 2, SS_FIELD_VALUE },
    { 2174, 4, SS_FIELD_VALUE }, { 2178, 4, SS_FIELD_VALUE }, { 2182, 8, SS_FIELD_VALUE },
    { 2208, 2, SS_FIELD_VALUE }, { 2210, 2, SS_FIELD_VALUE }, { 2212, 2, SS_FIELD_VALUE },
    { 2214, 4, SS_FIELD_VALUE }, { 2218, 4, SS_FIELD_VALUE }, { 2222, 8, SS_FIELD_VALUE },
    { 2248, 2, SS_FIELD_VALUE }, { 2250, 2, SS_FIELD_VALUE }, { 2252, 2, SS_FIELD_VALUE },
    { 2254, 4, SS_FIELD_VALUE }, { 2258, 4, SS_FIELD_VALUE }, { 2262, 8, SS_FIELD_VALUE },
    { 2288, 2, SS_FIELD_VALUE }, { 2290, 2, SS_FIELD_VALUE }, { 2292, 2, SS_FIELD_VALUE },
    { 2294, 4, SS_FIELD_VALUE }, { 2298, 4, SS_FIELD_VALUE }, { 2302, 8, SS_FIELD_VALUE },
    { 2318, 2, SS_FIELD_VALUE }, { 2320, 2, SS_FIELD_VALUE }, { 2324, 2, SS_FIELD_VALUE },
    { 2326, 4, SS_FIELD_VALUE }, { 2330, 8, SS_FIELD_VALUE }, { 2344, 3, SS_FIELD_VALUE },
    { 2347, 5, SS_FIELD_VALUE }, { 2370, 2, SS_FIELD_VALUE }, { 2372, 2, SS_FIELD_VALUE },
    { 2374, 2, SS_FIELD_VALUE }, { 2376, 4, SS_FIELD_VALUE }, { 2380, 4, SS_FIELD_VALUE },
    { 2384, 8, SS_FIELD_VALUE }, { 2410, 2, SS_FIELD_VALUE }, { 2412, 2, SS_FIELD_VALUE },
    { 2414, 2, SS_FIELD_VALUE }, { 2416, 4, SS_FIELD_VALUE }, { 2420, 4, SS_FIELD_VALUE },
    { 2424, 8, SS_FIELD_VALUE }, { 2449, 2, SS_FIELD_VALUE }, { 2451, 2, SS_FIELD_VALUE },
    { 2453, 2, SS_FIELD_VALUE }, { 2455, 4, SS_FIELD_VALUE }, { 2459, 4, SS_FIELD_VALUE },
    { 2463, 8, SS_FIELD_VALUE }, { 2488, 2, SS_FIELD_VALUE }, { 2492, 2, SS_FIELD_VALUE },
    { 2494, 2, SS_FIELD_VALUE }, { 2496, 4, SS_FIELD_VALUE }, { 2500, 4, SS_FIELD_VALUE },
    { 2504, 8, SS_FIELD_VALUE }, { 2530, 2, SS_FIELD_VALUE }, { 2532, 2, SS_FIELD_VALUE },
    { 2534, 2, SS_FIELD_VALUE }, { 2536, 4, SS_FIELD_VALUE }, { 2540, 4, SS_FIELD_VALUE },
    { 2544, 8, SS_FIELD_VALUE }, { 2570, 2, SS_FIELD_VALUE }, { 2572, 2, SS_FIELD_VALUE },
    { 2574, 2, SS_FIELD_VALUE }, { 2576, 4, SS_FIELD_VALUE }, { 2580, 4, SS_FIELD_VALUE },
    { 2584, 8, SS_FIELD_VALUE }, { 2622, 4, SS_FIELD_VALUE }, { 2626, 3, SS_FIELD_VALUE },
    { 2629, 5, SS_FIELD_VALUE }, { 2639, 5, SS_FIELD_VALUE }, { 2644, 5, SS_FIELD_VALUE },
    { 2649, 5, SS_FIELD_VALUE }, { 2654, 7, SS_FIELD_VALUE }, { 2661, 7, SS_FIELD_VALUE },
    { 2668, 7, SS_FIELD_VALUE }, { 2849, 8, SS_FIELD_VALUE }, { 2857, 2, SS_FIELD_VALUE },
    { 2859, 2, SS_FIELD_VALUE }, { 2861, 3, SS_FIELD_VALUE }, { 2865, 3, SS_FIELD_VALUE },
    { 2868, 9, SS_FIELD_VALUE },
    { 2887, 9, SS_FIELD_SUM },  /* REG_HOTCAKE_COOK */
    { 2896, 9, SS_FIELD_SUM },  /* REG_ICECREAM_COOK */
    { 2909, 10, SS_FIELD_VALUE }, { 2919, 10, SS_FIELD_VALUE }, { 2929, 10, SS_FIELD_VALUE },
    { 2939, 5, SS_FIELD_VALUE }, { 2944, 6, SS_FIELD_VALUE },
    { 2966, 9, SS_FIELD_SUM },  /* REG_AKIKAN_BADO */
    { 2980, 10, SS_FIELD_VALUE }, { 2997, 7, SS_FIELD_VALUE }, { 3006, 10, SS_FIELD_VALUE },
};
#define GAME_FLAGS_FIELDS ((uint16_t)(sizeof k_gameFlagsFields / sizeof k_gameFlagsFields[0]))

static const ss_region_t g_state_regions[] = {
    /* ---- story / event / game flags ---- */
    /* GameFlags: g_gameFlagsBuffer -> {u32 0x1000, u32 0xA00, ptr bits = block+16} + 832 B of
     * FLG_/REG_ bits (6656). ScriptTask_FirstTimeInit +0x1EE440 allocates it (memset +16, 0x340);
     * the serializer copies 4*((nA+nB+31)>>5) = 832 B to file +0x1E8C4. Calendar_TimeAdvance
     * clears ranges (PackedFlags_ClearRange24) and REG_ fields are multi-bit, so SS_BITS (merges
     * set and clear per bit) instead of OR. NULL after Game_OnSceneUnload_TeardownNpcAiAndSceneState. */
    /* Per PC: zone-2 flag 99 (bit 4096 + 99 = byte 524, 0x08), "this player is locked in a fight in
     * the room it is in": every boss and arena entry sets it (SetFlagBit(99, 1)), every leave and
     * defeat scene clears it, and 33 maps' barriers (MOBJ type 48, f13 = 99) stand while it is set.
     * Shared, one player's fight raised the barriers in the other players' rooms and its leave
     * dropped them under a fight (2026-10-20).
     * Per PC: FLG_QUEST_GEN_STOP (bit 334, byte 41 0x40), "no gates appear": Encounter_TickMonsterSpawnSlots
     * (+0x1E6240, read at +0x1E6277) keeps the room's spawn request while it is set; about 40 town-event
     * and story scenes set it for their scene's fight (Yokmir Forest's first visit: bank 212 type 69
     * map 271), Map_OnEnter_QueueMapEvents (+0x1EE7F3) clears it on every map entry, op 549 (+0x218AE6)
     * at a town event's end. Shared, the other player's next map entry cleared it on the scene's PC
     * (its gate then spawned during the story fight), and one player's scene stopped the gates on
     * another player's map (2026-10-21).
     * Per PC: zone-2 flags 352, 353 and 356..361 (bytes 556 0xF3, 557 0x03; worldobj 2026-10-21): two areas use them
     * as hold-down switch flags with opposite rest states. The Sechs Territory pillar zones (MOBJ 63 on
     * L43, L45..L49, L51..L54, L59) SET them every frame while nobody stands inside, the Floating Empire
     * floor switches (MOBJ 46 on E43/E46/E72/E75/E92) CLEAR them every frame while nobody stands on them
     * (Object_TickInteractiveFlagSyncAndScriptTrigger +0x14CE30), and entering E42/E45/E71/E73/E76/E90
     * clears 352/353/356/357. 354 and 355 are chest-opened flags (L48 / L49) and stay shared. Shared, a player in one area and a player in the other rewrote each other's bits
     * every frame. Each PC on a room computes them from every player's touch (world.c section 5), so
     * the doors, blocks and pillars they gate still agree there.
     * Per PC (lefts-world 2026-10-21): FLG_DATE_EVENT_EXEC (1041, byte 130 0x02), FLG_BOSS_BATTLE_NOW (1044,
     * byte 130 0x10) and FLG_SUBEV_ALL_DEEAT (1676, byte 209 0x10), "this player's date / boss rematch /
     * town-event fight is running": scenes set them (date scenes of map banks 36, 40, 64, 127, 129, 130, 134, 159; the
     * D02 / D18 rematch boxes; the Ambrosia fight of town event 115), Map_OnEnter_QueueMapEvents (calls at +0x1EE804,
     * +0x1EE810, +0x1EE81C) clears them on every map entry. Readers: NpcAi_TryCommitPendingMovementGatedByFlag0x411
     * (+0x1F2A9B: no town-event NPC movement during a date), em.bin 36 / 37 (the rematch boxes fire only while
     * 1044 is clear) and NpcAi_TickEventPriorityCascade (+0x1F2E96: no priority-1 event during that fight).
     * Shared, another player's map entry cleared them under the scene's player (a rematch box could fire
     * again mid-fight) and a late joiner's own box never fired. */
    /* sceneresults 2026-10-21: k_gameFlagsFields, the multi-bit fields merged as numbers (above) */
    { "game_flags", 0xE9E4B0, 1, SS_BITS, 0, 0, 0, 1, 0, 16, 832, 1, 0, 832, 0, 0, k_gameFlagsOwn,
      k_gameFlagsFields, GAME_FLAGS_FIELDS },

    /* ---- calendar / clock / weather ---- */
    /* Clock: g_calendarTask (Task_t*) -> work buffer at +0xB0 (Game_BootMainWorld +0x82EBB spawns
     * "time_task", work 0x148 B) = {u32 sec_q12, minute, hour, day 1..30, season 0..3, year}. Region =
     * minute..year (work +4, 20 B, least significant first). Seconds are left local so a message is
     * only produced once per game minute. Advanced per tick by Calendar_FastForwardForSleep
     * (+0x19BCF0, the task's tick: sec += work+0x30 while work+0x3C is set). The serializer copies
     * work+0..+23 to file +0x08. SSF_CUSTOM: mp.c should apply a later time through
     * Calendar_SetAbsoluteDateTimeAndAdvance (+0x19C1F0) so the per-hour callbacks fire. */
    SSR_PTR2("clock", 0xE96008, 0xB0, 1, 0, 4, 20, 1, 0, SS_MAX_LEX, 4, SSF_CUSTOM),
    /* Weather: g_weather (+0xE96010) -> weather work (WeatherTask_Spawn +0x19C4BD). The serializer
     * packs +0x38 (code/roll/pct/streak bits) and +0x40 (runey countdown + accumulator); the loader
     * writes +0x38, +0x40..+0x53 (roll +0x44, pct +0x48, streak +0x4C, runey +0x50), +0x70/+0x74
     * (weather code), +0x778 (storm dword) and +0x781 (heavy-storm byte). +0x3C (time accumulator)
     * and +0x62..+0x6F (wind, rolled from the gameplay RNG every tick) stay local. Host-only:
     * the host's daily roll is the world's weather. */
    SSR_PTR("weather_pack",  0xE96010, 0x38,  4,    SS_HOST_WINS, 0, SSF_HOST_ONLY),
    SSR_PTR("weather_state", 0xE96010, 0x40,  0x14, SS_HOST_WINS, 0, SSF_HOST_ONLY),
    SSR_PTR("weather_code",  0xE96010, 0x70,  8,    SS_HOST_WINS, 0, SSF_HOST_ONLY),
    SSR_PTR("weather_storm", 0xE96010, 0x778, 4,    SS_HOST_WINS, 0, SSF_HOST_ONLY),
    SSR_PTR("weather_heavy", 0xE96010, 0x781, 1,    SS_HOST_WINS, 0, SSF_HOST_ONLY),
    /* g_calendarDailyRandomSeed: rolled at the day change, saved to file +0x20698. */
    SSR_DIRECT("daily_seed", 0xE94F98, 4, SS_HOST_WINS, 0, SSF_HOST_ONLY),

    /* ---- wallet ---- */
    /* g_playerGold, g_playerLumber, g_playerStone, g_playerCompost (u32 x 4, +0xE94FA0..+0xE94FAF;
     * +0xE94FB0 has no reference). Save file +0x4C / +0x3C / +0x40 / +0x44. Both players spend and
     * earn at once: per-element deltas; the host clamps at 0 (the loader clamps gold 0..2e9,
     * materials 0..50000). */
    /* split so each can be made per-player at runtime (options "shared gold", "shared lumber and
     * stone", "shared compost and fodder"; the fodder bin is its own row below) */
    SSR_DIRECT("gold",         0xE94FA0, 4, SS_SUM, 4, SSF_CLAMP0),
    SSR_DIRECT("lumber_stone", 0xE94FA4, 8, SS_SUM, 4, SSF_CLAMP0),
    SSR_DIRECT("compost",      0xE94FAC, 4, SS_SUM, 4, SSF_CLAMP0),

    /* ---- shared storage (all item containers except the bag/equipment/rune pages) ---- */
    /* page index (ItemDatabase_t field, offset): fridge 3 +0x18 (990), storage chest 4 +0x20
     * (990, all upgrade tiers: capacity is fixed at 990, the tier is the REG_STORAGE_LV flag),
     * bookshelf 5 +0x28 (90), weapon rack 6 +0x30 (120), wardrobe/closet 7 +0x38 (120), farm
     * tool box 8 +0x40 (150), shipping bin 9 +0x48 (300), shop box 10 +0x50 (15).
     * Save file +0x62A4 / +0xCEEC / +0x18850 (packed u16) / +0x13B34 / +0x14854 / +0x15574 /
     * +0x165DC / +0x186AC. Byte-level host_wins (slots are moved and swapped). */
    SSR_ITEMPAGE("fridge",        0x18, 990),
    SSR_ITEMPAGE("storage_chest", 0x20, 990),
    SSR_ITEMPAGE("bookshelf",     0x28, 90),
    SSR_ITEMPAGE("weapon_rack",   0x30, 120),
    SSR_ITEMPAGE("wardrobe",      0x38, 120),
    SSR_ITEMPAGE("tool_box",      0x40, 150),
    SSR_ITEMPAGE("shipping_bin",  0x48, 300),
    SSR_ITEMPAGE("shop_box",      0x50, 15),
    /* g_playerInventoryFlags_word: dungeon area-clear / inventory flag bits (written by
     * Dungeon_OnAreaClear_AwardAchievement, read by Script_VMOp_QueryPlayerInventoryFlagBit). file +0x50 */
    SSR_DIRECT("inventory_flags", 0xE94F76, 2, SS_BITS, 0, 0),

    /* ---- farm fields (9 fields incl. dungeon fields) ---- */
    /* g_currentMapTiles (+0xE95D50) = the "ffarm" task work (FarmFieldTask_Spawn +0x184356, spawned
     * once per world by Game_BootMainWorld). +72: 9 pointers to 76 tiles x 64 B; the saved part
     * of a tile is qword +0 and dword +8 (file +0x18EA4). +144: 9 pointers to 18 soil records x
     * 16 B (file +0x1AEB4). +216: pointer to 8 x 128 B dynamic tile objects (file +0x1B8D4). */
    SSR_PTR2("crop_tiles",    0xE95D50, 72,  9, 8, 0, 12,   76, 64, SS_HOST_WINS, 0, SSF_CUSTOM),
    SSR_PTR2("soil_records",  0xE95D50, 144, 9, 8, 0, 288,  1,  0,  SS_HOST_WINS, 0, 0),
    SSR_PTR2("field_objects", 0xE95D50, 216, 1, 0, 0, 1024, 1,  0,  SS_HOST_WINS, 0, SSF_CUSTOM),
    /* today's collected search spots: g_gameGlobalsSlotTable.entries[1] (+0xE9C498) -> 220 B (file +0x1BCD4) */
    SSR_PTR("search_spots_today", 0xE9C498, 0, 220, SS_BITS, 0, 0),
    /* crop_best_quality: best shipped quality per crop link 38..92 (persisted in place, file
     * +0x1E669; read by Item_GetDefaultQualityForSeedItem). Only rises. */
    SSR_DIRECT("crop_best_quality", 0xE90F61, 55, SS_MAX, 1, 0),

    /* ---- NPCs: friendship, daily state, romance ---- */
    /* villager records (rf3BackupSaveDataBuild loop at +0x7E620 -> file +0x1DB14, 24 x 44 B).
     * Synced fields only; +188/+192/+196 (room, x, y) are local NPC positions, +20/+48/+72..+88
     * runtime state, +64 the actor pointer. */
    SSR_VILLAGER("npc_6",          6,   2, SS_HOST_WINS),
    /* +12 u32 friendship points, one host-wins unit (width 4): a guest's gift and the host's talk in
     * one delta window kept the bytes of both (0xF8 +4 on one PC, +15 on the other gave 0x1FC);
     * now one whole value wins. Npc_AddFriendshipXpAndProcessLevelUp (+0x225EA0) writes it.
     * +16..+19 (line cursor, +17, +18) are the appended "npc_talk_line" (task hearts). */
    SSR_PTR2("npc_friendship", 0xE9C490, 8, 23, 8, 12, 4, 1, 0, SS_HOST_WINS, 4, 0),
    SSR_VILLAGER("npc_26",         26,  1, SS_HOST_WINS),  /* the serializer saves byte +26 only; +27 is runtime */
    SSR_VILLAGER("npc_daily",      52,  4, SS_BITS),       /* talked/gift-today/dating/date-state bits */
    SSR_VILLAGER("npc_56",         56,  3, SS_HOST_WINS),
    SSR_VILLAGER("npc_outings",    214, 1, SS_HOST_WINS),  /* companion-out counter */
    SSR_VILLAGER("npc_220",        220, 14, SS_HOST_WINS),
    SSR_VILLAGER("npc_gift_bits",  249, 1, SS_BITS),       /* first-time gift bits */
    SSR_VILLAGER("npc_cards",      252, 4, SS_BITS),       /* cards received (-> file +0x21920) */
    /* NPC equipment-bonus records (27 x 100 B, level/HP/stats) for NPCs whose actor is not
     * loaded: persisted in place at file +0xB8, read by Equipment_ApplyBonuses, written by
     * Save_SerializePlayerEquipment / Sleep_RestPlayerAndVillagers. A loaded NPC holds its own
     * copy in actor stats+416 until it despawns. */
    SSR_DIRECT("npc_bonus", 0xE729B0, 2700, SS_HOST_WINS, 0, SSF_CUSTOM),
    /* NPC equipment (27 x 9 Save_Item_t, gifts of gear), persisted in place at file +0x1EC04 */
    SSR_DIRECT("npc_equipment", 0xE914FC, 6804, SS_HOST_WINS, 0, SSF_ITEMS),
    /* card bits for children 24..26 are written here directly; 1..23 mirror npc_cards on save */
    SSR_DIRECT("card_bits", 0xE94218, 108, SS_BITS, 0, 0),
    /* daily guest/traveller roster + child records (char 24..47): g_currentEventParticipantNpcList
     * object +0xE9E3B0, 244 B (file +0x1DF34) */
    SSR_DIRECT("guest_roster", 0xE9E3B0, 244, SS_HOST_WINS, 0, 0),
    /* today's gossip topic + used-topics mask (+0xE9B308 bytes 0..5; file +0x21AB4/+0x21AB8),
     * picked by Day_UpdateNpcDailyFlags */
    SSR_DIRECT("gossip_topic", 0xE9B308, 6, SS_HOST_WINS, 0, SSF_HOST_ONLY),
    /* family name string (19 B at +0xE3CBB7, file +0x1E656): read by Npc_GetDisplayName,
     * Text_PostProcessControlCodes, written by ScriptVMOp_CommitMarriageToSpouseAndFireAchievements */
    SSR_DIRECT("family_name", 0xE3CBB7, 19, SS_HOST_WINS, 0, SSF_CSTR),

    /* ---- requests / orders / town ---- */
    /* g_npcDailyRequestArray (+0xE9AC50) 0x534 B: 24 request slots, reward popup record, throw
     * templates, sub-event words (file +0x1E028) */
    /* the first word holds the town-event bits (0x4 = a town event was started): merged per bit */
    SSR_DIRECT("request_word", 0xE9AC50, 2, SS_BITS, 0, 0),
    SSR_DIRECT("requests", 0xE9AC52, 0x532, SS_HOST_WINS, 0, 0),
    SSR_DIRECT("today_request_npc", 0xE98DE4, 4, SS_HOST_WINS, 0, SSF_HOST_ONLY),
    /* PrincePointMenuState_t (+0xE9AC08, file +0x20710): +0 prince points, +4 tourists (counters,
     * concurrently earned/spent), +8 rank, +9 daily counter, +0xC license bits, rest */
    SSR_DIRECT("prince_points", 0xE9AC08, 8, SS_SUM, 4, SSF_CLAMP0),
    /* +8 rank, +0xC unlocks (orders' unlock and toggle bits; bit 20 new Shop Box record, bit 21 town
     * events paused), +0x10.. Shop Box today / record, wake-up call, enemy-level adjust. The unlocks
     * dword is a bitfield that two players' orders can change in one window (Effects_DispatchById
     * +0x1EA3C0 ORs or toggles one bit per order): merged per bit (commerce, 2026-10-21; host-wins
     * bytes kept only one of two orders whose bits share a byte, both paid). */
    SSR_DIRECT("prince_rank",    0xE9AC10, 4,  SS_HOST_WINS, 0, 0),
    SSR_DIRECT("prince_unlocks", 0xE9AC14, 4,  SS_BITS, 0, 0),
    SSR_DIRECT("prince_state",   0xE9AC18, 16, SS_HOST_WINS, 0, 0),
    /* g_effectAppliedBits (+0xE9AC28, 4 x u32, file +0x20730): party-join bits, festival
     * scheduled bitmap, effect-29 grants (Airship License), festivals ever ordered */
    SSR_DIRECT("effect_bits", 0xE9AC28, 16, SS_BITS, 0, 0),
    /* g_sakuraActiveTouristCount (+0xE9ABF8, 16 B, file +0x20700) */
    SSR_DIRECT("sakura_state", 0xE9ABF8, 16, SS_HOST_WINS, 0, 0),
    /* Archipelago item state (2026-10-23): +0xE9AC3C..+0xE9AC3F, no reference in RF4S.exe (+0xE9AC38 before it is
     * g_playerAppearanceCharId, per PC, not shared). The AP client writes the Lucky Charm level (+0xE9AC3C/3D) and the
     * special-item bits (Carmen's Bait, Aquaticus, Ventis, Fiersome, Pandora: +0xE9AC3E/3F) here on the host, and its
     * code caves read them (rva_fixups +0xE9AC3C); without this a guest's copies of those caves (apsession.c) always
     * read "not unlocked". The host's value, as the airship bits in script_dword after it. */
    SSR_DIRECT("ap_item_bits", 0xE9AC3C, 4, SS_HOST_WINS, 0, 0),
    /* script-owned dword (+0xE9AC40, file +0x20748; ScriptTask_FirstTimeInit) */
    SSR_DIRECT("script_dword", 0xE9AC40, 4, SS_HOST_WINS, 0, 0),
    /* furniture / tile-object registry 64 x 8 B (+0xE95D60, file +0x1E6A6) */
    SSR_DIRECT("entity_registry", 0xE95D60, 512, SS_HOST_WINS, 0, SSF_CUSTOM),
    /* recent taming items ring u16[3] (+0xE956A0 dword + +0xE956A4 word, file +0x1E6A0) */
    SSR_DIRECT("tame_ring", 0xE956A0, 6, SS_HOST_WINS, 0, 0),

    /* ---- barn / monsters ---- */
    /* g_MonsterFarmTable 200 x 36 B (+0xE98FB0, file +0x1BDB0) */
    /* this PC's own bytes of each record (location, position, work state, "actor here"): k_monsterTableOwn */
    { "monster_table", 0xE98FB0, 0, SS_HOST_WINS, 0, 0, 0, 1, 0, 0, 7200, 1, 0, 36, 0, 0, k_monsterTableOwn },
    /* barn monster equipment-bonus records 200 x 100 B (in place, file +0xB44) */
    SSR_DIRECT("monster_bonus", 0xE7343C, 20000, SS_HOST_WINS, 0, SSF_CUSTOM),
    /* g_farmMonsterMng (+0xE9ABE0, GameSystems_Init) +0..+249 barn names, +250 active count */
    SSR_PTR("barn_names", 0xE9ABE0, 0, 251, SS_HOST_WINS, 0, 0),
    /* +252 u16 fodder bin (file +0x48) */
    SSR_PTR("fodder", 0xE9ABE0, 252, 2, SS_SUM, 2, SSF_CLAMP0),
    /* boss defeat counts u8[54] for char 200..253 (in place, file +0x2069C, cap 32) */
    SSR_DIRECT("boss_defeats", 0xE92F94, 54, SS_MAX, 1, 0),

    /* ---- encyclopedia / records ---- */
    /* +0xE6F100, 0x10C8 B: 16 B header + 1106 x 30-bit best sale prices + int[33] craft level
     * records (file +0x20750) */
    SSR_DIRECT("sale_craft_records", 0xE6F100, 0x10C8, SS_HOST_WINS, 0, 0),
    /* item discovered bitset (in place, file +0x21818) */
    SSR_DIRECT("item_discovered", 0xE94110, 160, SS_BITS, 0, 0),
    /* shipped-once bitset (in place, file +0x21ABC) */
    SSR_DIRECT("shipped_once", 0xE943B4, 160, SS_BITS, 0, 0),
    /* g_fishCaughtBitfield (+0xE98F88, file +0x21900; reset on festival day) */
    SSR_DIRECT("fish_dex", 0xE98F88, 16, SS_BITS, 0, 0),
    /* biggest catch u16[36] (in place, file +0x219B4) and smallest u16[36] (file +0x219FC) */
    SSR_DIRECT("fish_biggest",  0xE942AC, 72, SS_MAX, 2, 0),
    SSR_DIRECT("fish_smallest", 0xE942F4, 72, SS_HOST_WINS, 0, 0),
    /* minimap reveal bitfield 1440 B (+0xE956B0, file +0x18904; Minimap_BuildForMap) */
    SSR_DIRECT("minimap_revealed", 0xE956B0, 1440, SS_BITS, 0, 0),

    /* ---- rf4_sys.sav (system file, k_sysFlagsOwn above) ---- */
    { "sys_flags", 0xE704B0, 0, SS_BITS, 0, 0, 0, 1, 0, 0, 20, 1, 0, 20, 0, 0, k_sysFlagsOwn },

    /* ---- difficulty (k_gsfOwn above): one player's choice is everyone's (2026-10-21) ---- */
    { "difficulty", 0xE94F6C, 0, SS_BITS, 0, 0, 0, 1, 0, 0, 4, 1, 0, 4, 0, 0, k_gsfOwn },

    /* ---- shops (task "commerce", 2026-10-21) ---- */
    /* g_playTimeSeconds (+0xE94F28, u32): the seed of every shop's daily random stock. rf4ShowcaseTask_Build
     * (+0x60EC0) seeds Shop_RollRandomInventory (+0x3B180) with the open shop's id
     * (g_pendingInteractionSubId, op 376) plus this value; Day_OnAdvance (+0x85AF9) and appInit (+0x891B0)
     * set it to PlayTime_GetSeconds (+0x3C2800), seconds since this PC's engine started, so each PC
     * showed different random pages. Its only reader is Game_GetPlayTimeSeconds (+0x3B170, the shop's
     * callback); it is not saved. Host-only: the host's day start is the world's. */
    SSR_DIRECT("shop_seed", 0xE94F28, 4, SS_HOST_WINS, 0, SSF_HOST_ONLY),
    /* The day's visitor offer (+0xE9B190..+0xE9B19A: offer item of category 0 and 52, wanted item, its
     * villager, price tier, alternative item, quantity), not saved: Daily_RollRandomVisitor (+0x1ECA80)
     * rolls it with the gameplay RNG in Day_OnAdvance_EventChecks (host) and in Schedule_RefreshKeyNpcs
     * at every load (each PC its own). Read by op 534 GetDailyVisitor (+0x2186F0): the Request Box's
     * daily "Ship: X" / "X needs Y x N" requests (bank 210). Host-only, as the host's daily roll. */
    SSR_DIRECT("daily_visitor", 0xE9B190, 11, SS_HOST_WINS, 0, SSF_HOST_ONLY),
    /* +0xE9B19B: which of those daily requests are still open; set by the roll, cleared by
     * Quest_OnComplete (+0x218060, records 99..102) and op 534 on the PC that runs the scene */
    SSR_DIRECT("daily_visitor_bits", 0xE9B19B, 1, SS_BITS, 0, 0),
    /* ---- task hearts (2026-10-21): villager record +16..+19 (talk line cursor +16, +17, +18), per byte
     * as before; split from "npc_friendship", whose friendship points are now one host-wins unit ---- */
    SSR_VILLAGER("npc_talk_line", 16, 4, SS_HOST_WINS),
    /* ---- apaudit 2026-10-23: the clock's rate, calendar work +0x30 (u32, Q12 seconds added per tick by
     * Calendar_FastForwardForSleep +0x19BCF0: "data_0 += work+0x30"). Game_BootMainWorld sets it to 0x1000 at
     * +0x82F02; Calendar_SetAbsoluteDateTimeAndAdvance (+0x19C25F), the script calendar ops (+0x20C726, +0x20C93D,
     * +0x20CB32, +0x20CCD8, +0x21D329), Player_SleepInBed (+0x1EF8A9), the respawn rewind (+0x88702) and the new
     * game (+0x88B0F) zero it only inside their own call and put it back (every user of g_calendarTask /
     * g_calendarTaskAlias checked). The Archipelago client's /ts command writes it on the host (time_pointer + 0x30,
     * through g_calendarTaskAlias +0xE12868, the same task). Not shared, a guest kept 1x: a faster host pulled the
     * guests' minutes along (region clock, later time wins) but a slower one was pulled up to 1x by its guests.
     * The host's rate is the world's; 0x1000 on both PCs (no AP session) changes nothing. ---- */
    SSR_PTR2("clock_rate", 0xE96008, 0xB0, 1, 0, 0x30, 4, 1, 0, SS_HOST_WINS, 4, SSF_HOST_ONLY),
};

#define STATE_REGION_COUNT ((int)(sizeof g_state_regions / sizeof g_state_regions[0]))
