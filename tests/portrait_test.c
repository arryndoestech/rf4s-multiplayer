/* portrait_test.c: the costume portrait rules (src/portrait_core.h) on a small copy of the game's tables. */
#include <stdio.h>
#include <string.h>
#include "portrait_core.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

/* a fake path table: file index -> name, laid out like rom:/face (rows 0, 3 and 9 of +0x4DA980) */
static const wchar_t *path(uint32_t i)
{
    static wchar_t bufs[2][128];
    static int which;
    wchar_t *buf = bufs[which ^= 1];   /* two calls in one expression keep both names */
    if (i >= 2371 && i <= 2375) { swprintf(buf, 128, L"rom:/face/00_PLAYER_M_body_%02u%s.bntx", i - 2371,
                                      i == 2373 ? L"_swim" : i == 2374 ? L"_room" : i == 2375 ? L"_wedding" : i == 2372 ? L"_sp1" : L""); return buf; }
    if (i >= 2376 && i < 2456) { swprintf(buf, 128, L"rom:/face/00_PLAYER_M_face_%03u_X.bntx", i - 2376); return buf; }
    if (i == 2456) return L"rom:/face/00_PLAYER_M_face_500_SP1.bntx";
    if (i >= 2589 && i <= 2594) { swprintf(buf, 128, L"rom:/face/02_CLORICA_body_%02u%s.bntx", i - 2589,
                                      i == 2591 ? L"_swim" : i == 2592 ? L"_room" : i == 2593 ? L"_wedding" : L"_sp"); return buf; }
    if (i >= 2595 && i < 2657) { swprintf(buf, 128, L"rom:/face/02_CLORICA_face_%03u.bntx", i - 2595); return buf; }
    if (i == 2657) return L"rom:/face/02_CLORICA_face_500_SP1.bntx";
    if (i == 2805) return L"rom:/face/06_BADO_body_00.bntx";
    if (i >= 2806 && i < 2838) { swprintf(buf, 128, L"rom:/face/06_BADO_face_%03u.bntx", i - 2806); return buf; }
    if (i == 2838) return L"rom:/face/07_MARGUERITE_body_00.bntx";
    if (i == 3784) return L"rom:/face/21_SYELZA_body_00.bntx";
    if (i == 3786) return L"rom:/face/21_SYELZA_body_02_SP2.bntx";
    return L"rom:/other/x.bin";
}

int main(void)
{
    uint16_t rows[PC_ROWS * 6];
    memset(rows, 0, sizeof rows);
    rows[0] = 2371; rows[1] = 2376; rows[2] = 2456;          /* Lest */
    rows[18] = 2589; rows[19] = 2595; rows[20] = 2657;       /* Clorica (row 3) */
    rows[42] = 2805; rows[43] = 2806;                        /* Bado (row 7) */
    rows[48] = 2838; rows[49] = 2844;                        /* Marguerite (row 8) */

    /* slots and icons */
    CHECK(pc_slot_of_char(2) == 2 && pc_slot_of_char(21) == 21);
    CHECK(pc_slot_of_char(309) == 24 && pc_slot_of_char(239) == 26 && pc_slot_of_char(24) == 27 && pc_slot_of_char(25) == 28);
    CHECK(pc_slot_of_char(0) == 0 && pc_slot_of_char(22) == 0 && pc_slot_of_char(23) == 0 && pc_slot_of_char(149) == 0 && pc_slot_of_char(100) == 0);
    for (int s = 1; s < PC_ROWS; s++) if (pc_char_of_slot(s)) CHECK(pc_slot_of_char(pc_char_of_slot(s)) == s);
    CHECK(pc_char_of_slot(0) == 0 && pc_char_of_slot(25) == 0 && pc_char_of_slot(22) == 0);
    CHECK(pc_hud_icon(2) == 4005 && pc_hud_icon(24) == 4028 && pc_hud_icon(309) == 4027 && pc_hud_icon(239) == 0 && pc_hud_icon(0) == 0);
    CHECK(pc_map_icon(2) == 4035 && pc_map_icon(24) == 4056 && pc_map_icon(309) == 4055 && pc_map_icon(239) == 0 && pc_map_icon(200) == 0);

    /* faces: the base moods stay, the rest by the table, out of range = normal */
    CHECK(pc_map_face(3, 0, 62) == 3 && pc_map_face(5, 1, 62) == 5);
    CHECK(pc_map_face(9, 0, 62) == 3);          /* Lest's closed-eye laugh -> smile */
    CHECK(pc_map_face(79, 0, 62) == 4);         /* face_079_SURPRISE -> surprised */
    CHECK(pc_map_face(42, 0, 62) == 3);         /* open-mouth laugh -> smile */
    CHECK(pc_map_face(80, 0, 62) == 0 && pc_map_face(-1, 0, 62) == 0 && pc_map_face(255, 0, 62) == 0);
    CHECK(pc_map_face(4, 0, 1) == 0);           /* a one-face character (Barrett) */
    CHECK(pc_map_face(4, 2, 62) == 0);          /* no such player row */
    for (int r = 0; r < 2; r++) for (int f = 0; f < PC_PLAYER_FACES; f++) CHECK(pc_player_mood[r][f] <= 5);
    for (int f = 0; f < 6; f++) CHECK(pc_player_mood[0][f] == f && pc_player_mood[1][f] == f);

    /* face sets end at the next file the table names, or where the names stop being this character's faces */
    CHECK(pc_face_count(2376, rows, path) == 80);
    CHECK(pc_face_count(2595, rows, path) == 62);
    CHECK(pc_face_count(2806, rows, path) == 32);
    CHECK(pc_face_count(0, rows, path) == 0);

    /* outfit bodies */
    CHECK(pc_body_ok(path(2589), path(2591), 2) && pc_body_ok(path(2589), path(2592), 3) && pc_body_ok(path(2589), path(2593), 4));
    CHECK(!pc_body_ok(path(2805), path(2807), 2));          /* Bado: the next file is a face */
    CHECK(!pc_body_ok(path(3784), path(3786), 2));          /* Ventuswill: body 2 is SP2 */
    CHECK(!pc_body_ok(path(2589), path(2590), 1));          /* SP is never kept */
    CHECK(!pc_body_ok(path(2589), path(2591), 3));          /* wrong outfit word */

    /* names */
    CHECK(pc_same_stem(L"rom:/face/02_CLORICA_face_000.bntx", L"rom:/face/02_CLORICA_face_061.bntx", L"_face_"));
    CHECK(!pc_same_stem(L"rom:/face/02_CLORICA_face_000.bntx", L"rom:/face/03_VOLCANON_face_000.bntx", L"_face_"));
    CHECK(!pc_same_stem(L"rom:/face/02_CLORICA_body_00.bntx", L"rom:/face/02_CLORICA_face_000.bntx", L"_face_"));

    /* the main characters (Lest / Frey) */
    CHECK(pc_mc_hud_icon(1217) == 4032 && pc_mc_hud_icon(1233) == 4033 && pc_mc_hud_icon(1218) == 0);
    CHECK(pc_mc_map_icon(1217) == 4062 && pc_mc_map_icon(1233) == 4063 && pc_mc_map_icon(0) == 0);
    CHECK(pc_mc_scale(1217) == 4096 && pc_mc_scale(1233) == 3904);
    CHECK(pc_gender_parse("lest") == 0 && pc_gender_parse("Frey") == 1 && pc_gender_parse(" FREY \r\n") == 1);
    CHECK(pc_gender_parse("") == -1 && pc_gender_parse(NULL) == -1 && pc_gender_parse("freya") == -1 && pc_gender_parse("les") == -1);
    CHECK(pc_gender_target(1, 1, 0, 0) == 1);    /* a guest in the host's world: its choice beats its record */
    CHECK(pc_gender_target(0, 1, -1, 1) == 0);   /* ... and a new character's host-given gender */
    CHECK(pc_gender_target(-1, 1, 1, 0) == 1);   /* no choice: the record */
    CHECK(pc_gender_target(-1, 1, -1, 0) == 0);  /* no choice, new character: as the world loaded it (the host's) */
    CHECK(pc_gender_target(1, 0, 0, 0) == 0);    /* the host / solo / its own save: never the choice */
    CHECK(pc_gender_target(1, 0, -1, 0) == 0);

    if (fails) { printf("portrait_test: %d failed\n", fails); return 1; }
    printf("portrait_test: all passed\n");
    return 0;
}
