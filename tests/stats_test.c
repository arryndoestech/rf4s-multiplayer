/* Standalone test of the session stats (src/stats_logic.h; build: tests\build_tests.bat).
 * Counting (saturating), the own column moving with the player index, the M_STATS round trip between two
 * books (and older / newer / cut messages), the own column never taken from the network, players
 * joining and leaving, the cells and headers, the stat.* summary lines, and the shipping bin's diff. */
#include <stdio.h>
#include <string.h>
#include "../src/stats_logic.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

int main(void)
{
    StBook host, guest;
    MsgStats m;
    uint8_t raw[sizeof(MsgStats) + 16];
    char buf[4096], cell[64];
    int idx[4], n, len, k;

    /* counting */
    st_reset(&host, 0);
    CHECK(host.me == 0 && host.p[0].seen && host.p[0].present);
    st_add(&host, ST_DEFEATS, 3);
    st_add(&host, ST_DEFEATS, 2);
    st_add(&host, ST_SHIP_GOLD, 1200);
    st_add(&host, ST_N, 5);                 /* out of range: ignored */
    st_add(&host, -1, 5);
    CHECK(host.p[0].v[ST_DEFEATS] == 5 && host.p[0].v[ST_SHIP_GOLD] == 1200);
    st_add(&host, ST_DMG_DEALT, 0xFFFFFFF0u);
    st_add(&host, ST_DMG_DEALT, 0x100u);    /* saturates */
    CHECK(host.p[0].v[ST_DMG_DEALT] == 0xFFFFFFFFu);

    /* an unknown index: nothing counted until it is known; then the column moves along */
    st_reset(&guest, -1);
    st_add(&guest, ST_FISH, 1);
    CHECK(guest.me == -1);
    st_set_me(&guest, 1);
    st_add(&guest, ST_FISH, 2);
    CHECK(guest.me == 1 && guest.p[1].v[ST_FISH] == 2);
    st_set_me(&guest, 2);                   /* a different guest number: the own numbers move */
    CHECK(guest.me == 2 && guest.p[2].v[ST_FISH] == 2 && guest.p[1].v[ST_FISH] == 0 && !guest.p[1].seen);
    st_add(&guest, ST_TAMED, 1);
    st_add(&guest, ST_SECONDS, 3725);

    /* the round trip */
    len = st_pack(&guest, 65, &m);
    CHECK(len == (int)sizeof m && m.type == 65 && m.from == 2 && m.ver == ST_VER && m.n == ST_N);
    CHECK(st_unpack(&host, (const uint8_t *)&m, len, -1) == 2);
    CHECK(host.p[2].have && host.p[2].seen && host.p[2].v[ST_FISH] == 2 && host.p[2].v[ST_TAMED] == 1);
    CHECK(host.p[0].v[ST_DEFEATS] == 5);   /* own column untouched */
    /* the host relays with `from` = the sender it knows; the own index is refused */
    len = st_pack(&host, 65, &m);
    CHECK(st_unpack(&host, (const uint8_t *)&m, len, -1) == -1);
    CHECK(st_unpack(&guest, (const uint8_t *)&m, len, 0) == 0 && guest.p[0].v[ST_DEFEATS] == 5 && guest.p[0].v[ST_SHIP_GOLD] == 1200);
    CHECK(st_unpack(&guest, (const uint8_t *)&m, len, 2) == -1);   /* claims to be me */
    CHECK(st_unpack(&guest, (const uint8_t *)&m, len, 7) == -1);
    CHECK(st_unpack(&guest, (const uint8_t *)&m, 3, 0) == -1);     /* too short for the head */
    /* a newer summary replaces the old one whole */
    st_reset(&host, 0);
    st_add(&host, ST_FAINTS, 1);
    len = st_pack(&host, 65, &m);
    CHECK(st_unpack(&guest, (const uint8_t *)&m, len, 0) == 0 && guest.p[0].v[ST_DEFEATS] == 0 && guest.p[0].v[ST_FAINTS] == 1);
    /* an older build (fewer counters) and a newer one (more): missing are 0, extra ignored */
    memset(raw, 0, sizeof raw);
    raw[0] = 65; raw[1] = 1; raw[2] = 1; raw[3] = 2;
    { uint32_t a = 7, b = 9; memcpy(raw + ST_MSG_HEAD, &a, 4); memcpy(raw + ST_MSG_HEAD + 4, &b, 4); }
    CHECK(st_unpack(&guest, raw, ST_MSG_HEAD + 8, -1) == 1);
    CHECK(guest.p[1].v[0] == 7 && guest.p[1].v[1] == 9 && guest.p[1].v[2] == 0 && guest.p[1].v[ST_SECONDS] == 0);
    raw[3] = (uint8_t)(ST_N + 4);
    for (k = 0; k < ST_N + 4; k++) { uint32_t v = 100 + k; memcpy(raw + ST_MSG_HEAD + 4 * k, &v, 4); }
    CHECK(st_unpack(&guest, raw, ST_MSG_HEAD + 4 * (ST_N + 4), -1) == 1 && guest.p[1].v[ST_N - 1] == 100 + ST_N - 1);
    /* a cut message: only the whole values it holds */
    raw[3] = ST_N;
    CHECK(st_unpack(&guest, raw, ST_MSG_HEAD + 4 * 3 + 2, -1) == 1 && guest.p[1].v[2] == 102 && guest.p[1].v[3] == 0);

    /* players: names, leaving, the session's end */
    st_player(&guest, 0, 1, "Lest");
    st_player(&guest, 2, 0, "Frey");        /* own: always present */
    st_player(&guest, 3, 0, "");
    CHECK(!guest.p[3].seen && guest.p[2].present && !strcmp(guest.p[0].name, "Lest"));
    st_player(&guest, 1, 0, "Mi;ch=ael");
    CHECK(guest.p[1].seen && !guest.p[1].present && !strcmp(guest.p[1].name, "Mi ch ael"));
    n = st_columns(&guest, idx);
    CHECK(n == 3 && idx[0] == 0 && idx[1] == 1 && idx[2] == 2);
    st_header(&guest, 2, buf, sizeof buf);
    CHECK(!strcmp(buf, "Frey (you)"));
    st_header(&guest, 1, buf, sizeof buf);
    CHECK(!strcmp(buf, "Mi ch ael (left)"));
    st_header(&guest, 0, buf, sizeof buf);
    CHECK(!strcmp(buf, "Lest"));
    st_end(&guest);
    CHECK(!guest.p[0].present && guest.p[2].present && guest.p[0].v[ST_FAINTS] == 1);

    /* cells */
    st_cell(&guest, 2, ST_SECONDS, cell, sizeof cell);
    CHECK(!strcmp(cell, "1:02:05"));
    st_cell(&guest, 0, ST_FAINTS, cell, sizeof cell);
    CHECK(!strcmp(cell, "1"));
    guest.p[0].v[ST_SHIP_GOLD] = 4500;
    st_cell(&guest, 0, ST_SHIP_GOLD, cell, sizeof cell);
    CHECK(!strcmp(cell, "4500 G"));
    st_player(&guest, 3, 1, "Late");
    st_cell(&guest, 3, ST_DEFEATS, cell, sizeof cell);
    CHECK(!strcmp(cell, "-"));              /* seen, no summary yet */

    /* the summary lines */
    len = st_format_lines(&guest, buf, sizeof buf);
    CHECK(len == (int)strlen(buf));
    {
        const char *e = "stat.players: 1=Lest; 2=Mi ch ael; 3=Frey (this PC); 4=Late (no summary)\r\n";
        CHECK(!strncmp(buf, e, strlen(e)));
    }
    CHECK(strstr(buf, "stat.faints: 1=1; 2=") != NULL);
    CHECK(strstr(buf, "stat.session_seconds: 1=0; 2=0; 3=3725; 4=-\r\n") != NULL);
    CHECK(strstr(buf, "stat.shipped_gold: 1=4500;") != NULL);
    {   /* every line is "key: value" with CRLF, one per counter plus the players line */
        int lines = 0;
        const char *p = buf;
        while ((p = strstr(p, "\r\n"))) { lines++; p += 2; }
        CHECK(lines == ST_N + 1);
        for (k = 0; k < ST_N; k++) { char key[64]; snprintf(key, sizeof key, "stat.%s: ", k_stKey[k]); CHECK(strstr(buf, key) != NULL); }
    }
    len = st_format_lines(&guest, buf, 40);   /* a small buffer: cut, still terminated */
    CHECK(len == 39 && buf[39] == 0);
    st_reset(&host, -1);
    len = st_format_lines(&host, buf, sizeof buf);
    CHECK(!strncmp(buf, "stat.players: none\r\n", 20));

    /* the shipping bin: units in 48-byte slots, the diff of one screen */
    {
        uint8_t page[48 * 4];
        uint16_t w;
        uint32_t du, dg;
        memset(page, 0, sizeof page);
        w = (uint16_t)(3u << 11 | 120); memcpy(page, &w, 2);
        w = (uint16_t)(1u << 11 | 0);   memcpy(page + 48, &w, 2);    /* no item id: empty */
        w = (uint16_t)(0u << 11 | 77);  memcpy(page + 96, &w, 2);    /* count 0: empty */
        w = (uint16_t)(31u << 11 | 5);  memcpy(page + 144, &w, 2);
        CHECK(st_units(page, 4, 48) == 34);
        st_bin_diff(10, 1000, 14, 1600, &du, &dg);
        CHECK(du == 4 && dg == 600);
        st_bin_diff(10, 1000, 6, 500, &du, &dg);   /* taken out: nothing */
        CHECK(du == 0 && dg == 0);
        st_bin_diff(10, 1000, 10, 1300, &du, &dg); /* swapped for dearer items, no new units: nothing */
        CHECK(du == 0 && dg == 0);
    }

    if (fails) { printf("stats_test: %d FAILED\n", fails); return 1; }
    printf("stats_test: all passed\n");
    return 0;
}
