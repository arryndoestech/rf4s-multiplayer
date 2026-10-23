/* mapreveal_test.c - mapreveal: the shared map reveal rules (mapreveal_logic.h) and the region they ride on,
 * run through the real state_sync engine: a host and two guests, the minimap bitfield as an SS_BITS
 * region of 1440 bytes (as "minimap_revealed" in state_regions.h). Built and run by tests/build_tests.bat. */
#include "state_sync.h"
#include "state_regions.h"
#include "mapreveal_logic.h"
#include <stdio.h>
#include <string.h>

static int g_fail;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

static void setb(uint8_t *b, int n) { b[n >> 3] |= (uint8_t)(1u << (n & 7)); }

/* ---- mr_union_into ---- */
static void test_union(void)
{
    uint8_t live[MR_BYTES], keep[MR_BYTES];
    memset(live, 0, sizeof live); memset(keep, 0, sizeof keep);
    setb(live, 3); setb(live, 900);
    setb(keep, 3); setb(keep, 10); setb(keep, 871); setb(keep, 875);
    CHECK(mr_union_into(live, keep, MR_BYTES) == 3, "union adds the three bits live lacks");
    CHECK(mr_bit(live, 3) && mr_bit(live, 10) && mr_bit(live, 871) && mr_bit(live, 875) && mr_bit(live, 900), "union keeps live's own bits");
    CHECK(mr_union_into(live, keep, MR_BYTES) == 0, "a second union adds nothing");
}

/* ---- mr_scan ---- */
static int32_t g_recs[MR_MAPS * MR_REC_INTS];

static void recs_init(void)
{
    int m;
    memset(g_recs, 0, sizeof g_recs);
    for (m = 0; m < MR_MAPS; m++) {
        int32_t *r = g_recs + m * MR_REC_INTS;
        r[0] = m / 10;                      /* sheet */
        r[3] = 16 * (m % 10); r[4] = 8;     /* rectangle */
        r[5] = (m % 10 == 7) ? 0 : 40;      /* map x7: no rectangle (a town or an interior) */
        r[6] = (m % 10 == 7) ? 0 : 30;
    }
}

static void test_scan(void)
{
    uint8_t prev[MR_BYTES], cur[MR_BYTES];
    uint16_t out[8];
    int n, whole, i;
    recs_init();
    memset(prev, 0, sizeof prev); memset(cur, 0, sizeof cur);
    setb(prev, 20); setb(cur, 20);          /* known already */
    setb(cur, 21);                          /* same sheet (2), a rectangle: drawn */
    setb(cur, 27);                          /* same sheet, no rectangle: nothing to draw */
    setb(cur, 25);                          /* the room on display: drawn by its own entry */
    setb(cur, 35);                          /* another sheet */
    setb(cur, 873);                         /* the complete bit of sheet 1: not on display */
    n = mr_scan(prev, cur, MR_BYTES, g_recs, MR_MAPS, 25, out, 8, &whole);
    CHECK(n == 1 && out[0] == 21 && !whole, "scan a: one room of this sheet (n %d)", n);
    CHECK(!memcmp(prev, cur, MR_BYTES), "scan a: every new bit handled");
    n = mr_scan(prev, cur, MR_BYTES, g_recs, MR_MAPS, 25, out, 8, &whole);
    CHECK(n == 0 && !whole, "scan b: nothing new");

    /* more rooms than one call draws: the rest stays for the next call */
    for (i = 0; i < 6; i++) setb(cur, 50 + i);   /* sheet 5: 50..55 */
    setb(cur, 58); setb(cur, 59);
    n = mr_scan(prev, cur, MR_BYTES, g_recs, MR_MAPS, 56, out, 3, &whole);
    CHECK(n == 3 && out[0] == 50 && out[1] == 51 && out[2] == 52, "scan c: the first three (n %d)", n);
    n = mr_scan(prev, cur, MR_BYTES, g_recs, MR_MAPS, 56, out, 3, &whole);
    CHECK(n == 3 && out[0] == 53 && out[1] == 54 && out[2] == 55, "scan c: the next three (n %d)", n);
    n = mr_scan(prev, cur, MR_BYTES, g_recs, MR_MAPS, 56, out, 3, &whole);
    CHECK(n == 2 && out[0] == 58 && out[1] == 59, "scan c: the last two (n %d)", n);
    CHECK(!memcmp(prev, cur, MR_BYTES), "scan c: all handled");

    /* the sheet on display was finished by another player: drawn whole, no single rooms */
    setb(cur, 61); setb(cur, MR_SHEET_BIT0 + 6);
    n = mr_scan(prev, cur, MR_BYTES, g_recs, MR_MAPS, 60, out, 8, &whole);
    CHECK(n == 0 && whole, "scan d: whole sheet (n %d whole %d)", n, whole);

    /* a maze floor on display: nothing drawn, everything taken */
    setb(cur, 441); setb(cur, 444);
    n = mr_scan(prev, cur, MR_BYTES, g_recs, MR_MAPS, 445, out, 8, &whole);
    CHECK(n == 0 && !whole && !memcmp(prev, cur, MR_BYTES), "scan e: maze floor");
    /* a maze floor that appears on a sheet's list is never drawn as a room (it has no rectangle of its own) */
    g_recs[443 * MR_REC_INTS] = 44;  /* sheet of 440..449 is 44 anyway */
    setb(cur, 443);
    n = mr_scan(prev, cur, MR_BYTES, g_recs, MR_MAPS, 440, out, 8, &whole);
    CHECK(n == 0, "scan f: maze floor bit not drawn (n %d)", n);

    /* cleared bits (a new game) are taken without drawing */
    memset(cur, 0, sizeof cur);
    n = mr_scan(prev, cur, MR_BYTES, g_recs, MR_MAPS, 25, out, 8, &whole);
    CHECK(n == 0 && !whole && !memcmp(prev, cur, MR_BYTES), "scan g: cleared");
    /* no table or a room out of range: nothing drawn */
    setb(cur, 21);
    n = mr_scan(prev, cur, MR_BYTES, NULL, MR_MAPS, 25, out, 8, &whole);
    CHECK(n == 0 && !whole && mr_bit(prev, 21), "scan h: no table");
}

/* ---- the region through the engine ---- */
enum { RVA_BITS = 0x100 };
static const ss_region_t T[] = { SSR_DIRECT("minimap_revealed", RVA_BITS, MR_BYTES, SS_BITS, 0, 0) };
typedef struct { uint8_t img[0x100 + MR_BYTES]; ss_ctx *c; } side_t;
static side_t H, A, B;   /* A = host peer 0, B = host peer 1 */
static uint8_t *bits(side_t *s) { return s->img + RVA_BITS; }
static uint8_t g_buf[64 * 1024];

static void host_full_to(int peer, side_t *g, int keepLocal)
{
    int n = ssx_full_snapshot_for_peer(H.c, peer, g_buf, sizeof g_buf);
    CHECK(n > 0, "full for peer %d", peer);
    if (n > 0) CHECK((keepLocal ? ssx_apply_full_keep_local(g->c, g_buf, n) : ssx_apply_from_peer(g->c, 0, g_buf, n)) == 0, "apply full");
}
static void guest_send(side_t *g, int peer)
{
    int n = ssx_collect_for_peer(g->c, 0, g_buf, sizeof g_buf);
    if (n > 0) CHECK(ssx_apply_from_peer(H.c, peer, g_buf, n) == 0, "host applies guest %d", peer);
}
static void host_send(int peer, side_t *g)
{
    int n = ssx_collect_for_peer(H.c, peer, g_buf, sizeof g_buf);
    if (n > 0) CHECK(ssx_apply_from_peer(g->c, 0, g_buf, n) == 0, "guest %d applies host", peer);
}
static void round_trip(void)   /* every guest's changes to the host and the host's to every guest, twice */
{
    int k;
    for (k = 0; k < 2; k++) { guest_send(&A, 0); guest_send(&B, 1); host_send(0, &A); host_send(1, &B); }
}
static void set_enabled(int on)
{
    ssx_set_region_enabled(H.c, 0, on); ssx_set_region_enabled(A.c, 0, on); ssx_set_region_enabled(B.c, 0, on);
}

static void test_engine(int withUnion)
{
    uint8_t keep[MR_BYTES];
    memset(&H, 0, sizeof H); memset(&A, 0, sizeof A); memset(&B, 0, sizeof B);
    H.c = ssx_create(1, H.img, T, 1, NULL, NULL);
    A.c = ssx_create(0, A.img, T, 1, NULL, NULL);
    B.c = ssx_create(0, B.img, T, 1, NULL, NULL);
    CHECK(H.c && A.c && B.c, "create");
    /* the host's save: maps 1, 2 and the complete bit of sheet 0; guest A loads the same save (a copy) */
    setb(bits(&H), 1); setb(bits(&H), 2); setb(bits(&H), MR_SHEET_BIT0);
    memcpy(bits(&A), bits(&H), MR_BYTES);
    ssx_peer_join(H.c, 0);
    host_full_to(0, &A, 0);
    /* shared (the default): A enters map 100, the host 101; both reach both */
    setb(bits(&A), 100); setb(bits(&H), 101);
    round_trip();
    CHECK(mr_bit(bits(&H), 100) && mr_bit(bits(&A), 101), "shared: each other's maps");
    /* a late joiner (B) gets the whole union from its full */
    memcpy(bits(&B), bits(&H), MR_BYTES);
    bits(&B)[0] = 0;                        /* B's copy of the save is older: no 1, 2 */
    ssx_peer_join(H.c, 1);
    host_full_to(1, &B, 0);
    CHECK(mr_bit(bits(&B), 1) && mr_bit(bits(&B), 100) && mr_bit(bits(&B), 101), "late joiner: the union");

    /* option off: nothing moves */
    set_enabled(0);
    setb(bits(&A), 200); setb(bits(&H), 300); setb(bits(&B), 400);
    round_trip();
    CHECK(!mr_bit(bits(&H), 200) && !mr_bit(bits(&A), 300) && !mr_bit(bits(&A), 400) && !mr_bit(bits(&H), 400), "off: each PC's own");

    /* option on again, in mp.c's order: M_OPTIONS is applied on the guests before the host's full
     * (mapreveal_set_shared keeps a guest's copy), then the full, then mapreveal_on_full_applied */
    set_enabled(1);
    memcpy(keep, bits(&A), MR_BYTES);
    host_full_to(0, &A, 1);
    if (withUnion) mr_union_into(bits(&A), keep, MR_BYTES);
    {
        uint8_t keepB[MR_BYTES];
        memcpy(keepB, bits(&B), MR_BYTES);
        host_full_to(1, &B, 1);
        if (withUnion) mr_union_into(bits(&B), keepB, MR_BYTES);
    }
    round_trip();
    if (withUnion) {
        CHECK(mr_bit(bits(&H), 200) && mr_bit(bits(&H), 300) && mr_bit(bits(&H), 400), "on again: the host has the union");
        CHECK(!memcmp(bits(&A), bits(&H), MR_BYTES) && !memcmp(bits(&B), bits(&H), MR_BYTES), "on again: every PC the same");
        CHECK(mr_bit(bits(&A), 400) && mr_bit(bits(&B), 200), "on again: guest to guest through the host");
    } else {
        /* without the union the host's full replaces what the guests explored while it was off */
        CHECK(!mr_bit(bits(&H), 200) && !mr_bit(bits(&A), 200) && !mr_bit(bits(&B), 400), "control: lost without the union");
    }
    ssx_destroy(H.c); ssx_destroy(A.c); ssx_destroy(B.c);
}

int main(void)
{
    test_union();
    test_scan();
    test_engine(1);
    test_engine(0);
    if (g_fail) { printf("mapreveal_test: %d failure(s)\n", g_fail); return 1; }
    printf("mapreveal_test: all passed\n");
    return 0;
}
