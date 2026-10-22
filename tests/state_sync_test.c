/* state_sync engine test: one host and two guests, each with its own fake module image and
 * heap blocks reached through pointers (like RF4S's globals). Build + run:
 *   cmd //c "C:\abs\path\tests\build_state_sync_test.bat" */
#include "state_sync.h"
#include "state_regions.h"
#include "desync.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- test table: one row per rule / addressing mode ---- */
enum { R_FLAGS, R_WALLET, R_BOX, R_CLOCK, R_WEATHER, R_CROPS, R_BOSS, R_N };
static const ss_region_t T[] = {
    SSR_PTR("flags", 0x100, 16, 64, SS_BITS, 0, 0),
    SSR_DIRECT("wallet", 0x200, 16, SS_SUM, 4, SSF_CLAMP0),
    SSR_PTR2("box", 0x300, 0x18, 1, 0, 24, 28, 10, 48, SS_HOST_WINS, 0, 0),
    SSR_PTR2("clock", 0x400, 0xB0, 1, 0, 4, 20, 1, 0, SS_MAX_LEX, 4, SSF_CUSTOM),
    SSR_PTR("weather", 0x500, 0x38, 4, SS_HOST_WINS, 0, SSF_HOST_ONLY),
    SSR_PTR2("crops", 0x600, 72, 3, 8, 0, 12, 4, 64, SS_HOST_WINS, 0, 0),
    SSR_DIRECT("boss", 0x700, 8, SS_MAX, 1, 0),
};

typedef struct {
    const char *name;
    uint8_t img[0x1000];
    uint8_t flags[16 + 64];
    uint8_t itemdb[0x60];
    uint8_t page[24 + 48 * 10];
    uint8_t task[0xB8];
    uint8_t work[0x50];
    uint8_t weather[0x40];
    uint8_t farm[0x60];
    uint8_t field[3][64 * 4];
    int ready;
    int hook_calls;
    ss_ctx *c;
} side_t;

static side_t H, G1, G2;   /* G1 = host peer 0, G2 = host peer 1 */

static void setptr(uint8_t *at, void *p) { memcpy(at, &p, sizeof p); }
static int ready_cb(void *ctx) { return ((side_t *)ctx)->ready; }
static int hook_cb(void *ctx, int region, uint32_t off, void *dst, const void *src, uint32_t len)
{
    side_t *s = (side_t *)ctx;
    (void)off;
    if (region == R_CLOCK) { s->hook_calls++; memcpy(dst, src, len); return 1; }
    return 0;
}

static int32_t *gold(side_t *s) { return (int32_t *)(s->img + 0x200); }
static uint8_t *slot(side_t *s, int k) { return s->page + 24 + 48 * k; }
static uint32_t *clk(side_t *s) { return (uint32_t *)(s->work + 4); } /* minute, hour, day, season, year */

static void side_init(side_t *s, const char *name, int is_host, unsigned seed)
{
    int k, f;
    memset(s, 0, sizeof *s);
    s->name = name;
    s->ready = 1;
    setptr(s->img + 0x100, s->flags);
    setptr(s->img + 0x300, s->itemdb);
    setptr(s->itemdb + 0x18, s->page);
    setptr(s->img + 0x400, s->task);
    setptr(s->task + 0xB0, s->work);
    setptr(s->img + 0x500, s->weather);
    setptr(s->img + 0x600, s->farm);
    for (f = 0; f < 3; f++) setptr(s->farm + 72 + 8 * f, s->field[f]);
    /* per-side garbage outside the synced bytes: slot back-pointers and flags */
    for (k = 0; k < 10; k++) { setptr(slot(s, k) + 32, s->page); slot(s, k)[28] = (uint8_t)seed; }
    for (k = 0; k < (int)sizeof s->work; k++) s->work[k] = (uint8_t)(seed + k);
    s->c = ssx_create(is_host, s->img, T, R_N, ready_cb, s);
    ssx_set_write_hook(s->c, hook_cb, s);
}

/* world state the host starts with (the guests get different garbage) */
static void seed_world(side_t *s, unsigned v)
{
    int k, f, t;
    gold(s)[0] = 1000; gold(s)[1] = 50; gold(s)[2] = 60; gold(s)[3] = 70;
    for (k = 0; k < 64; k++) s->flags[16 + k] = (uint8_t)(v * 7 + k);
    for (k = 0; k < 10; k++) memset(slot(s, k), (int)(v + k), 28);
    clk(s)[0] = 5; clk(s)[1] = 10; clk(s)[2] = 3; clk(s)[3] = 1; clk(s)[4] = 2;
    memset(s->weather + 0x38, (int)v, 4);
    for (f = 0; f < 3; f++) for (t = 0; t < 4; t++) memset(s->field[f] + 64 * t, (int)(v + f * 4 + t), 12);
    memset(s->img + 0x700, (int)v & 3, 8);
}

/* compare every synced byte of two sides */
static int same(side_t *a, side_t *b, const char *what)
{
    int k, f, t, ok = 1;
    if (memcmp(a->flags + 16, b->flags + 16, 64)) { ok = 0; printf("  %s: flags differ\n", what); }
    if (memcmp(gold(a), gold(b), 16)) {
        ok = 0; printf("  %s: wallet %d/%d vs %d/%d\n", what, gold(a)[0], gold(a)[1], gold(b)[0], gold(b)[1]);
    }
    for (k = 0; k < 10; k++)
        if (memcmp(slot(a, k), slot(b, k), 28)) { ok = 0; printf("  %s: box slot %d differs\n", what, k); }
    if (memcmp(clk(a), clk(b), 20)) { ok = 0; printf("  %s: clock differs\n", what); }
    if (memcmp(a->weather + 0x38, b->weather + 0x38, 4)) { ok = 0; printf("  %s: weather differs\n", what); }
    for (f = 0; f < 3; f++) for (t = 0; t < 4; t++)
        if (memcmp(a->field[f] + 64 * t, b->field[f] + 64 * t, 12)) { ok = 0; printf("  %s: crop %d.%d differs\n", what, f, t); }
    if (memcmp(a->img + 0x700, b->img + 0x700, 8)) { ok = 0; printf("  %s: boss differs\n", what); }
    return ok;
}

static int all_same(const char *what)
{
    int a = same(&H, &G1, what), b = same(&H, &G2, what);
    return a && b;
}

static uint8_t buf[1 << 16];

/* deliver one round each way; returns the number of messages moved */
static int round_trip(void)
{
    int moved = 0, n;
    n = ssx_collect_for_peer(G1.c, 0, buf, sizeof buf);
    if (n > 0) { moved++; CHECK(ssx_apply_from_peer(H.c, 0, buf, n) == 0, "host apply G1"); }
    n = ssx_collect_for_peer(G2.c, 0, buf, sizeof buf);
    if (n > 0) { moved++; CHECK(ssx_apply_from_peer(H.c, 1, buf, n) == 0, "host apply G2"); }
    n = ssx_collect_for_peer(H.c, 0, buf, sizeof buf);
    if (n > 0) { moved++; CHECK(ssx_apply_from_peer(G1.c, 0, buf, n) == 0, "G1 apply"); }
    n = ssx_collect_for_peer(H.c, 1, buf, sizeof buf);
    if (n > 0) { moved++; CHECK(ssx_apply_from_peer(G2.c, 0, buf, n) == 0, "G2 apply"); }
    return moved;
}

static int pump(void)
{
    int r;
    for (r = 0; r < 20; r++) if (!round_trip()) return r;
    CHECK(0, "no quiescence after 20 rounds");
    return r;
}

static void join(side_t *g, int peer)
{
    int n;
    ssx_peer_join(H.c, peer);
    CHECK(ssx_peer_needs_full(H.c, peer), "peer %d needs full", peer);
    n = ssx_full_snapshot_for_peer(H.c, peer, buf, sizeof buf);
    CHECK(n > 0 && n <= ssx_full_size(H.c), "full snapshot %d", n);
    CHECK(ssx_apply_from_peer(g->c, 0, buf, n) == 0, "guest apply full");
    CHECK(!ssx_need_full(g->c), "guest still needs full");
}

/* ---- per-byte own bits (ss_region_t ign_*): this PC's bits are never sent and never overwritten ----
 * The real patterns: the difficulty word (k_gsfOwn: only 0x4000 Easy / 0x8000 Hard are shared) and
 * game_flags (k_gameFlagsOwn: festival registers, zone-2 flag 99), plus the ign_off / ign_mask form. */
enum { O_GSF, O_GFLAGS, O_RECS, O_N };
static const ss_region_t TO[] = {
    { "difficulty", 0x100, 0, SS_BITS,      0, 0, 0, 1, 0, 0,  4,   1, 0, 4,   0, 0,    k_gsfOwn },
    { "game_flags", 0x200, 1, SS_BITS,      0, 0, 0, 1, 0, 16, 832, 1, 0, 832, 0, 0,    k_gameFlagsOwn },
    { "recs",       0x300, 0, SS_HOST_WINS, 0, 0, 0, 1, 0, 0,  16,  1, 0, 4,   1, 0xF0, NULL },
};
static const uint32_t k_osize[O_N] = { 4, 832, 16 };

typedef struct {
    uint8_t img[0x400];
    uint8_t gf[16 + 832];
    uint8_t own[O_N][832];   /* this side's own bits as they must stay */
    ss_ctx *c;
} oside_t;

static uint8_t *obytes(oside_t *s, int r) { return r == O_GSF ? s->img + 0x100 : r == O_GFLAGS ? s->gf + 16 : s->img + 0x300; }
static uint8_t omask(int r, uint32_t k)
{
    return r == O_GSF ? k_gsfOwn[k] : r == O_GFLAGS ? k_gameFlagsOwn[k] : (k % 4 == 1 ? 0xF0 : 0);
}

static void oside_init(oside_t *s, int is_host, unsigned seed)
{
    int r;
    uint32_t k;
    memset(s, 0, sizeof *s);
    setptr(s->img + 0x200, s->gf);
    for (r = 0; r < O_N; r++)
        for (k = 0; k < k_osize[r]; k++) obytes(s, r)[k] = (uint8_t)(seed * 31 + k * 7 + r);
    s->c = ssx_create(is_host, s->img, TO, O_N, NULL, NULL);
}

static void own_save(oside_t *s)
{
    int r;
    uint32_t k;
    for (r = 0; r < O_N; r++) for (k = 0; k < k_osize[r]; k++) s->own[r][k] = obytes(s, r)[k] & omask(r, k);
}

/* g's shared bits equal h's, and both sides' own bits are what they saved */
static int own_ok(oside_t *g, oside_t *h, const char *what)
{
    int r, ok = 1;
    uint32_t k;
    for (r = 0; r < O_N; r++)
        for (k = 0; k < k_osize[r]; k++) {
            uint8_t m = omask(r, k), gv = obytes(g, r)[k], hv = obytes(h, r)[k];
            if ((gv & ~m) != (hv & ~m) || (gv & m) != g->own[r][k] || (hv & m) != h->own[r][k]) {
                printf("  %s: %s byte %u: guest %02X host %02X own %02X\n", what, TO[r].name, k, gv, hv, m);
                ok = 0;
                break;
            }
        }
    return ok;
}

static int opump(oside_t *h, oside_t *g1, oside_t *g2)
{
    int r, n, moved = 1, rounds = 0;
    for (r = 0; r < 20 && moved; r++) {
        moved = 0;
        if ((n = ssx_collect_for_peer(g1->c, 0, buf, sizeof buf)) > 0) { moved++; ssx_apply_from_peer(h->c, 0, buf, n); }
        if ((n = ssx_collect_for_peer(g2->c, 0, buf, sizeof buf)) > 0) { moved++; ssx_apply_from_peer(h->c, 1, buf, n); }
        if ((n = ssx_collect_for_peer(h->c, 0, buf, sizeof buf)) > 0) { moved++; ssx_apply_from_peer(g1->c, 0, buf, n); }
        if ((n = ssx_collect_for_peer(h->c, 1, buf, sizeof buf)) > 0) { moved++; ssx_apply_from_peer(g2->c, 0, buf, n); }
        if (moved) rounds++;
    }
    return rounds;
}

static void ojoin(oside_t *h, oside_t *g, int peer)
{
    int n;
    ssx_peer_join(h->c, peer);
    n = ssx_full_snapshot_for_peer(h->c, peer, buf, sizeof buf);
    CHECK(n > 0 && ssx_apply_from_peer(g->c, 0, buf, n) == 0, "own bits: full for peer %d", peer);
}

static void test_own_bits(void)
{
    static oside_t h, g1, g2;
    int n;
    CHECK(k_gameFlagsOwn[524] == 0x08 && k_gsfOwn[1] == 0x3F, "own patterns as documented (flag 99, difficulty bits)");
    /* festivals: the presents (bits 1233..1255) and the group talk (1270, 1271) are per PC, REG_FES_STATUS
     * (1231..1232) stays shared: bit 1231 is byte 153 bit 7, bit 1232 byte 154 bit 0 */
    CHECK(k_gameFlagsOwn[153] == 0x7F && k_gameFlagsOwn[154] == 0xFE && k_gameFlagsOwn[155] == 0xFF
          && k_gameFlagsOwn[156] == 0xFF && k_gameFlagsOwn[157] == 0 && k_gameFlagsOwn[158] == 0xC0,
          "own patterns as documented (festival presents and group talk; festival phase shared)");
    /* lefts-world: FLG_DATE_EVENT_EXEC 1041 (byte 130 bit 1), FLG_BOSS_BATTLE_NOW 1044 (bit 4), FLG_SUBEV_ALL_DEEAT 1676 (byte 209 bit 4) */
    CHECK(k_gameFlagsOwn[130] == 0x12 && k_gameFlagsOwn[209] == 0x10, "own patterns as documented (flags 1041, 1044, 1676)");
    oside_init(&h, 1, 1); oside_init(&g1, 0, 2); oside_init(&g2, 0, 3);
    CHECK(h.c && g1.c && g2.c, "own bits: create");
    if (!h.c || !g1.c || !g2.c) return;
    /* Easy on the host, Hard plus other state bits on the guests */
    h.img[0x101] = 0x4C; g1.img[0x101] = 0x83; g2.img[0x101] = 0x8F;
    own_save(&h); own_save(&g1); own_save(&g2);

    /* a full snapshot carries the shared bits only */
    ojoin(&h, &g1, 0); ojoin(&h, &g2, 1);
    CHECK(own_ok(&g1, &h, "full") && own_ok(&g2, &h, "full"), "own bits survive the full snapshot");
    CHECK((g1.img[0x101] & 0xC0) == 0x40 && (g1.img[0x101] & 0x3F) == 0x03, "difficulty from the host, state bits kept (%02X)", g1.img[0x101]);
    CHECK(opump(&h, &g1, &g2) == 0, "own bits: quiet after the full");

    /* own bits change on every PC: nothing is sent */
    g1.img[0x100] ^= 0xFF; g1.img[0x101] ^= 0x3F; g1.gf[16 + 524] ^= 0x08; g1.gf[16 + 150] ^= 0xFE; g1.img[0x305] ^= 0xF0;
    h.img[0x103] ^= 0xFF; h.gf[16 + 139] ^= 0x07; h.img[0x301] ^= 0xF0;
    g2.gf[16 + 153] ^= 0x7F;
    own_save(&h); own_save(&g1); own_save(&g2);
    CHECK(ssx_collect_for_peer(g1.c, 0, buf, sizeof buf) == 0, "guest's own bits are not sent");
    CHECK(ssx_collect_for_peer(g2.c, 0, buf, sizeof buf) == 0, "guest's own bits are not sent (g2)");
    CHECK(ssx_collect_for_peer(h.c, 0, buf, sizeof buf) == 0 && ssx_collect_for_peer(h.c, 1, buf, sizeof buf) == 0,
          "host's own bits are not sent");

    /* shared bits in the same bytes as own ones: G1 picks Normal->Hard and sets flag bits beside flag 99 */
    g1.img[0x101] = (uint8_t)((g1.img[0x101] & 0x3F) | 0x80);
    g1.gf[16 + 524] ^= 0x01; g1.gf[16 + 524] ^= 0x80; g1.gf[16 + 200] ^= 0x10;
    g1.img[0x305] ^= 0x0F;                                  /* shared low nibble beside an own high one */
    g1.img[0x306] = 0x5A;
    opump(&h, &g1, &g2);
    CHECK(own_ok(&g1, &h, "guest edit") && own_ok(&g2, &h, "guest edit (g2)"), "guest's shared bits arrive, own bits untouched");
    CHECK((h.img[0x101] & 0xC0) == 0x80 && (g2.img[0x101] & 0xC0) == 0x80, "Hard reached host and g2");

    /* the host's shared change, every PC's own bits differ */
    h.img[0x101] &= 0x3F;                                   /* Normal */
    h.gf[16 + 138] ^= 0x01; h.gf[16 + 524] ^= 0x04;         /* bit 0 of 138 and bit 2 of 524 are shared */
    h.img[0x301] ^= 0x0F; h.img[0x30C] = 0x77;
    opump(&h, &g1, &g2);
    CHECK(own_ok(&g1, &h, "host edit") && own_ok(&g2, &h, "host edit (g2)"), "host's shared bits arrive, own bits untouched");

    /* a later full (a resync) still keeps the guest's own bits */
    g2.gf[16 + 524] ^= 0x08; own_save(&g2);
    ssx_peer_leave(h.c, 1);
    ojoin(&h, &g2, 1);
    CHECK(own_ok(&g2, &h, "resync"), "own bits survive a second full");
    n = opump(&h, &g1, &g2);
    CHECK(n == 0, "own bits: quiet at the end (%d rounds)", n);
    ssx_destroy(h.c); ssx_destroy(g1.c); ssx_destroy(g2.c);
}

/* ---- host-wins numbers (width 4, task hearts 2026-10-21): a villager's friendship points changed on
 * two PCs in one delta window. Per byte, the guest's carried byte joined the host's low byte
 * (0xF8 +4 on the host, +15 on a guest gave 0x1FC); per element, the host's whole value wins. ---- */
enum { HU_BYTES, HU_UNITS, HU_N };
static const ss_region_t THU[] = {
    SSR_DIRECT("fp_bytes", 0x100, 8, SS_HOST_WINS, 0, 0),
    SSR_DIRECT("fp_units", 0x200, 8, SS_HOST_WINS, 4, 0),
};
typedef struct { uint8_t img[0x400]; ss_ctx *c; } huside_t;
static uint32_t *hu(huside_t *s, int r) { return (uint32_t *)(s->img + (r == HU_BYTES ? 0x100 : 0x200)); }
static int hupump(huside_t *h, huside_t *g1, huside_t *g2)
{
    int r, n, moved = 1, rounds = 0;
    for (r = 0; r < 20 && moved; r++) {
        moved = 0;
        if ((n = ssx_collect_for_peer(g1->c, 0, buf, sizeof buf)) > 0) { moved++; CHECK(ssx_apply_from_peer(h->c, 0, buf, n) == 0, "hu: host apply g1"); }
        if ((n = ssx_collect_for_peer(g2->c, 0, buf, sizeof buf)) > 0) { moved++; CHECK(ssx_apply_from_peer(h->c, 1, buf, n) == 0, "hu: host apply g2"); }
        if ((n = ssx_collect_for_peer(h->c, 0, buf, sizeof buf)) > 0) { moved++; CHECK(ssx_apply_from_peer(g1->c, 0, buf, n) == 0, "hu: g1 apply"); }
        if ((n = ssx_collect_for_peer(h->c, 1, buf, sizeof buf)) > 0) { moved++; CHECK(ssx_apply_from_peer(g2->c, 0, buf, n) == 0, "hu: g2 apply"); }
        if (moved) rounds++;
    }
    return rounds;
}
static void test_hw_units(void)
{
    static huside_t h, g1, g2;
    static const ss_region_t bad[] = { SSR_DIRECT("odd", 0x100, 6, SS_HOST_WINS, 4, 0) };
    static const ss_region_t bad3[] = { SSR_DIRECT("w3", 0x100, 6, SS_HOST_WINS, 3, 0) };
    huside_t *all[3] = { &h, &g1, &g2 };
    int i, n;
    CHECK(!ssx_create(1, h.img, bad, 1, NULL, NULL), "host-wins width 4 needs a size that is a multiple of 4");
    CHECK(!ssx_create(1, h.img, bad3, 1, NULL, NULL), "host-wins width 3 is refused");
    for (i = 0; i < 3; i++) {
        memset(all[i]->img, 0x5A + i, sizeof all[i]->img);      /* garbage before the full */
        all[i]->c = ssx_create(i == 0, all[i]->img, THU, HU_N, NULL, NULL);
    }
    CHECK(h.c && g1.c && g2.c, "hu: create");
    if (!h.c || !g1.c || !g2.c) return;
    hu(&h, HU_BYTES)[0] = 0xF8; hu(&h, HU_BYTES)[1] = 0x100;
    hu(&h, HU_UNITS)[0] = 0xF8; hu(&h, HU_UNITS)[1] = 0x100;
    for (i = 1; i < 3; i++) {
        ssx_peer_join(h.c, i - 1);
        n = ssx_full_snapshot_for_peer(h.c, i - 1, buf, sizeof buf);
        CHECK(n > 0 && ssx_apply_from_peer(all[i]->c, 0, buf, n) == 0, "hu: full for g%d", i);
        CHECK(hu(all[i], HU_UNITS)[0] == 0xF8 && hu(all[i], HU_UNITS)[1] == 0x100, "hu: full applied whole on g%d", i);
    }
    CHECK(hupump(&h, &g1, &g2) == 0, "hu: quiet after the full");

    /* one window: the host +4 (talk), g1 +15 (gift) */
    hu(&h, HU_BYTES)[0] += 4;  hu(&g1, HU_BYTES)[0] += 15;
    hu(&h, HU_UNITS)[0] += 4;  hu(&g1, HU_UNITS)[0] += 15;
    hupump(&h, &g1, &g2);
    for (i = 0; i < 3; i++)
        CHECK(hu(all[i], HU_UNITS)[0] == 0xFC, "hu: element wins whole on side %d (%X)", i, hu(all[i], HU_UNITS)[0]);
    CHECK(hu(&h, HU_BYTES)[0] == 0x1FC, "per byte the carried byte joins the host's (the old hazard, %X)", hu(&h, HU_BYTES)[0]);

    /* a guest's change nobody else made is taken; a byte-1-only change still moves the whole element */
    hu(&g2, HU_UNITS)[1] = 0x200;
    hupump(&h, &g1, &g2);
    for (i = 0; i < 3; i++) CHECK(hu(all[i], HU_UNITS)[1] == 0x200, "hu: g2's change reached side %d (%X)", i, hu(all[i], HU_UNITS)[1]);

    /* the host and a guest change different elements in one window: both are kept */
    hu(&h, HU_UNITS)[0] = 0x1234; hu(&g1, HU_UNITS)[1] = 0x3456;
    hupump(&h, &g1, &g2);
    for (i = 0; i < 3; i++)
        CHECK(hu(all[i], HU_UNITS)[0] == 0x1234 && hu(all[i], HU_UNITS)[1] == 0x3456, "hu: both elements kept on side %d", i);
    n = hupump(&h, &g1, &g2);
    CHECK(n == 0, "hu: quiet at the end (%d rounds)", n);
    for (i = 0; i < 3; i++) ssx_destroy(all[i]->c);
}

/* ---- scene results (task sceneresults 2026-10-21): a scene's writes must stick. Each case below was a
 * demonstrated failure of the engine (cutscene research, writes_test.c) and fails without the fix:
 *   1  story progress written on two PCs in one window merged per bit into 14 (10 and 12 written)
 *   2  a guest's unsent story write and +500 G were erased by a full snapshot (day change, resync)
 *   3  the host dropped a guest's deltas during its night; now held and applied before the morning
 *   5  counters: two increments in one window lost one (6) or merged into a third value (4)
 *   6  own bits (FLG_QUEST_GEN_STOP 334, REG_SKILL_TALK_*) stay on their PC
 * The table is the real game_flags row (own bits and fields), the real wallet and prince point rows, a
 * two-word later-wins clock and a host-wins record. ---- */
enum { SR_GF, SR_GOLD, SR_PP, SR_CLOCK, SR_REC, SR_N };
static const ss_region_t TSR[] = {
    { "game_flags", 0x100, 1, SS_BITS, 0, 0, 0, 1, 0, 16, 832, 1, 0, 832, 0, 0, k_gameFlagsOwn, k_gameFlagsFields, GAME_FLAGS_FIELDS },
    SSR_DIRECT("gold", 0x200, 4, SS_SUM, 4, SSF_CLAMP0),
    SSR_DIRECT("prince_points", 0x210, 8, SS_SUM, 4, SSF_CLAMP0),
    SSR_DIRECT("clock", 0x220, 8, SS_MAX_LEX, 4, 0),
    SSR_DIRECT("rec", 0x240, 16, SS_HOST_WINS, 0, 0),
};
typedef struct { uint8_t img[0x400]; uint8_t gf[16 + 832]; ss_ctx *c; } srside_t;
static srside_t SH, SG, SG2;

static uint8_t *srbits(srside_t *s) { return s->gf + 16; }
/* GameFlags_WritePackedBits layout: bit `off` is the field's most significant bit */
static void wf(srside_t *s, int off, int w, uint32_t v)
{
    int i;
    for (i = 0; i < w; i++) {
        int n = off + i, b = (int)((v >> (w - 1 - i)) & 1);
        if (b) srbits(s)[n >> 3] |= (uint8_t)(1 << (n & 7)); else srbits(s)[n >> 3] &= (uint8_t)~(1 << (n & 7));
    }
}
static uint32_t rf(srside_t *s, int off, int w)
{
    uint32_t v = 0;
    int i;
    for (i = 0; i < w; i++) v = (v << 1) | ((srbits(s)[(off + i) >> 3] >> ((off + i) & 7)) & 1u);
    return v;
}
static int32_t *srgold(srside_t *s) { return (int32_t *)(s->img + 0x200); }
static uint32_t *srclk(srside_t *s) { return (uint32_t *)(s->img + 0x220); }
static uint8_t *srrec(srside_t *s) { return s->img + 0x240; }

static void srside_init(srside_t *s, int host)
{
    void *p;
    if (s->c) ssx_destroy(s->c);
    memset(s, 0, sizeof *s);
    p = s->gf;
    memcpy(s->img + 0x100, &p, sizeof p);
    s->c = ssx_create(host, s->img, TSR, SR_N, NULL, NULL);
}
static int sr_g2h(srside_t *g, int peer)
{
    int n = ssx_collect_for_peer(g->c, 0, buf, sizeof buf);
    if (n > 0) CHECK(ssx_apply_from_peer(SH.c, peer, buf, n) == 0, "sr: host apply");
    return n > 0;
}
static int sr_h2g(srside_t *g, int peer)
{
    int n = ssx_collect_for_peer(SH.c, peer, buf, sizeof buf);
    if (n > 0) CHECK(ssx_apply_from_peer(g->c, 0, buf, n) == 0, "sr: guest apply");
    return n > 0;
}
static void sr_pump(void)
{
    int r;
    for (r = 0; r < 20; r++) {
        int a = sr_g2h(&SG, 0), b = sr_g2h(&SG2, 1), x = sr_h2g(&SG, 0), y = sr_h2g(&SG2, 1);
        if (!a && !b && !x && !y) return;
    }
    CHECK(0, "sr: no quiescence");
}
/* the host's full for both guests (after ssx_rebaseline, as mp.c does), applied with (keep 1) or without
 * (keep 0) the guests' unsent changes */
static void sr_full(int keep)
{
    int k, n;
    for (k = 0; k < 2; k++) {
        srside_t *g = k ? &SG2 : &SG;
        n = ssx_full_snapshot_for_peer(SH.c, k, buf, sizeof buf);
        CHECK(n > 0, "sr: full");
        if (n > 0) CHECK((keep ? ssx_apply_full_keep_local(g->c, buf, n) : ssx_apply_from_peer(g->c, 0, buf, n)) == 0, "sr: apply full");
    }
}
static void sr_fresh(void)
{
    int n, k;
    srside_t *g[2];
    g[0] = &SG; g[1] = &SG2;
    srside_init(&SH, 1); srside_init(&SG, 0); srside_init(&SG2, 0);
    *srgold(&SH) = 1000;
    srclk(&SH)[0] = 10; srclk(&SH)[1] = 3;
    for (k = 0; k < 2; k++) {
        ssx_peer_join(SH.c, k);
        n = ssx_full_snapshot_for_peer(SH.c, k, buf, sizeof buf);
        CHECK(n > 0 && ssx_apply_from_peer(g[k]->c, 0, buf, n) == 0, "sr: join %d", k);
    }
    sr_pump();
}

enum { MAIN = 0, MAIN_W = 9, BREAD = 204, BREAD_W = 9, SUBEV_NOW = 162, SUBEV_W = 9 };

static void test_scene_results(void)
{
    int n, k, ok;
    uint32_t conf;
    {   /* the real field table: the story is the one max field, eight counters are sums */
        int maxes = 0, sums = 0;
        for (k = 0; k < GAME_FLAGS_FIELDS; k++) {
            maxes += k_gameFlagsFields[k].rule == SS_FIELD_MAX;
            sums += k_gameFlagsFields[k].rule == SS_FIELD_SUM;
        }
        CHECK(GAME_FLAGS_FIELDS == 339 && maxes == 1 && sums == 8, "field table: %d fields, %d max, %d sum", GAME_FLAGS_FIELDS, maxes, sums);
        CHECK(k_gameFlagsFields[0].bit == 0 && k_gameFlagsFields[0].width == 9 && k_gameFlagsFields[0].rule == SS_FIELD_MAX,
              "REG_MAIN_SCENARIO (bits 0..8) is the max field");
        /* REG_SKILL_TALK_VIZNAR .. _SYELZA, bits 906..989, are own bits */
        for (ok = 1, k = 906; k < 990; k++) ok &= (k_gameFlagsOwn[k >> 3] >> (k & 7)) & 1;
        CHECK(ok && !((k_gameFlagsOwn[113] >> 1) & 1) && !((k_gameFlagsOwn[123] >> 6) & 1), "REG_SKILL_TALK_* (906..989) are own bits, 905 / 990 shared");
    }
    sr_fresh();
    CHECK(SH.c && SG.c && SG2.c && *srgold(&SG) == 1000, "sr: setup");
    if (!SH.c || !SG.c || !SG2.c) return;

    /* 1. story progress, written on two PCs in one window: the larger value, never a third one */
    wf(&SH, MAIN, MAIN_W, 9); sr_pump();
    wf(&SH, MAIN, MAIN_W, 10); wf(&SG, MAIN, MAIN_W, 12);
    sr_g2h(&SG, 0); sr_h2g(&SG, 0); sr_pump();
    CHECK(rf(&SH, MAIN, MAIN_W) == 12 && rf(&SG, MAIN, MAIN_W) == 12 && rf(&SG2, MAIN, MAIN_W) == 12,
          "1 story max: %u / %u / %u (want 12; per bit it was 14)", rf(&SH, MAIN, MAIN_W), rf(&SG, MAIN, MAIN_W), rf(&SG2, MAIN, MAIN_W));
    wf(&SH, MAIN, MAIN_W, 13); wf(&SG, MAIN, MAIN_W, 20);
    sr_h2g(&SG, 0); sr_g2h(&SG, 0); sr_pump();       /* the other order */
    CHECK(rf(&SH, MAIN, MAIN_W) == 20 && rf(&SG, MAIN, MAIN_W) == 20 && rf(&SG2, MAIN, MAIN_W) == 20, "1 story max, host first: %u", rf(&SH, MAIN, MAIN_W));
    wf(&SG2, MAIN, MAIN_W, 15); sr_pump();           /* a stale lower write never lowers it */
    CHECK(rf(&SH, MAIN, MAIN_W) == 20 && rf(&SG2, MAIN, MAIN_W) == 20, "1 story never lower: %u / %u", rf(&SH, MAIN, MAIN_W), rf(&SG2, MAIN, MAIN_W));

    /* 1b. any other field: one value, taken or refused whole (REG_SUBEV_NOW): host 10 and guest 12 from 9 */
    wf(&SH, SUBEV_NOW, SUBEV_W, 9); sr_pump();
    conf = ssx_stats(SH.c)->conflicts;
    wf(&SH, SUBEV_NOW, SUBEV_W, 10); wf(&SG, SUBEV_NOW, SUBEV_W, 12);
    sr_g2h(&SG, 0); sr_h2g(&SG, 0); sr_pump();
    CHECK(rf(&SH, SUBEV_NOW, SUBEV_W) == 10 && rf(&SG, SUBEV_NOW, SUBEV_W) == 10 && rf(&SG2, SUBEV_NOW, SUBEV_W) == 10,
          "1b value field: the host value 10 everywhere (%u / %u / %u)", rf(&SH, SUBEV_NOW, SUBEV_W), rf(&SG, SUBEV_NOW, SUBEV_W), rf(&SG2, SUBEV_NOW, SUBEV_W));
    CHECK(ssx_stats(SH.c)->conflicts == conf + 1, "1b one conflict counted");
    wf(&SG2, SUBEV_NOW, SUBEV_W, 0); sr_pump();      /* nobody else changed it: the guest value is taken */
    CHECK(rf(&SH, SUBEV_NOW, SUBEV_W) == 0 && rf(&SG, SUBEV_NOW, SUBEV_W) == 0, "1b uncontested guest write taken");

    /* 1c. fields in a message that must be split: no field is ever cut (each arrives whole) */
    for (k = 1; k < GAME_FLAGS_FIELDS; k++) {
        const ss_field_t *f = &k_gameFlagsFields[k];
        wf(&SG, f->bit, f->width, (uint32_t)((uint32_t)k * 2654435761u) & ((1u << f->width) - 1));
    }
    for (k = 0; k < 400; k++) {
        n = ssx_collect_for_peer(SG.c, 0, buf, 40);
        if (n <= 0) break;
        CHECK(ssx_apply_from_peer(SH.c, 0, buf, n) == 0, "1c split apply");
    }
    sr_pump();
    for (ok = 1, k = 1; k < GAME_FLAGS_FIELDS; k++) {
        const ss_field_t *f = &k_gameFlagsFields[k];
        uint32_t want = (uint32_t)((uint32_t)k * 2654435761u) & ((1u << f->width) - 1);
        if (f->rule == SS_FIELD_SUM) continue;   /* sums add to the old value */
        if (rf(&SH, f->bit, f->width) != want || rf(&SG2, f->bit, f->width) != want) {
            ok = 0;
            printf("  field %u/%u: host %u want %u\n", f->bit, f->width, rf(&SH, f->bit, f->width), want);
            break;
        }
    }
    CHECK(ok, "1c every field arrives whole through 40-byte messages");

    /* 2. a guest's unsent writes survive a full snapshot (the host's day change, a resync) */
    sr_fresh();
    wf(&SH, MAIN, MAIN_W, 9); sr_pump();
    wf(&SG, MAIN, MAIN_W, 10);                       /* the guest's type 57 scene: AdvanceStoryProgress(10) */
    *srgold(&SG) += 500;                             /* ModifyPlayerResource(gold, add, 500) */
    ssx_rebaseline(SH.c);
    sr_full(1);                                      /* arrives before the guest's next collect */
    CHECK(rf(&SG, MAIN, MAIN_W) == 10 && *srgold(&SG) == 1500, "2 kept over the full: story %u gold %d", rf(&SG, MAIN, MAIN_W), *srgold(&SG));
    sr_pump();
    CHECK(rf(&SH, MAIN, MAIN_W) == 10 && *srgold(&SH) == 1500 && *srgold(&SG2) == 1500,
          "2 and sent after it: host story %u gold %d", rf(&SH, MAIN, MAIN_W), *srgold(&SH));
    /* the plain full (the old path, still used for a shared night) replaces them */
    wf(&SG, MAIN, MAIN_W, 11); *srgold(&SG) += 1;
    ssx_rebaseline(SH.c); sr_full(0); sr_pump();
    CHECK(rf(&SG, MAIN, MAIN_W) == 10 && *srgold(&SG) == 1500, "2 plain full still replaces (night mornings)");

    /* 2a. ... without reverting what the host decided: the host changes in the full win */
    wf(&SH, SUBEV_NOW, SUBEV_W, 3); srrec(&SH)[0] = 1; srrec(&SH)[1] = 1; srbits(&SH)[70] = 0x0F; sr_pump();
    wf(&SH, SUBEV_NOW, SUBEV_W, 5);                  /* the host value ... */
    wf(&SG, SUBEV_NOW, SUBEV_W, 7);                  /* ... and the guest value, unsent */
    srrec(&SH)[0] = 2; srrec(&SG)[0] = 3;            /* a host-wins byte changed on both */
    srrec(&SG)[1] = 4;                               /* only the guest changed this one */
    srbits(&SH)[70] = 0x1C;                         /* bits 560..567 (no field): host clears 0, 1, sets 4 */
    srbits(&SG)[70] = 0x2E;                         /* guest clears 0, sets 5 */
    *srgold(&SH) -= 200; *srgold(&SG) -= 100;
    ssx_rebaseline(SH.c);
    sr_full(1);
    sr_pump();
    CHECK(rf(&SH, SUBEV_NOW, SUBEV_W) == 5 && rf(&SG, SUBEV_NOW, SUBEV_W) == 5, "2a value field: the host 5 stands (%u / %u)",
          rf(&SH, SUBEV_NOW, SUBEV_W), rf(&SG, SUBEV_NOW, SUBEV_W));
    CHECK(srrec(&SH)[0] == 2 && srrec(&SG)[0] == 2 && srrec(&SH)[1] == 4 && srrec(&SG2)[1] == 4,
          "2a host-wins: the host byte stands (%d), the guest change kept (%d)", srrec(&SG)[0], srrec(&SH)[1]);
    CHECK(srbits(&SH)[70] == 0x3C && srbits(&SG)[70] == 0x3C && srbits(&SG2)[70] == 0x3C,
          "2a bits: %02X / %02X (want 3C: bit 1 cleared by the host, bit 5 set by the guest)", srbits(&SH)[70], srbits(&SG)[70]);
    CHECK(*srgold(&SH) == 1200 && *srgold(&SG) == 1200, "2a both spends count: %d / %d", *srgold(&SH), *srgold(&SG));

    /* 2b. a story value the host advanced meanwhile: the larger one stays */
    wf(&SG, MAIN, MAIN_W, 14); wf(&SH, MAIN, MAIN_W, 12);
    ssx_rebaseline(SH.c); sr_full(1); sr_pump();
    CHECK(rf(&SH, MAIN, MAIN_W) == 14 && rf(&SG, MAIN, MAIN_W) == 14, "2b story max over a full: %u / %u", rf(&SH, MAIN, MAIN_W), rf(&SG, MAIN, MAIN_W));

    /* 2c. in flight when the full is built: the crossing echo still restores it, and nothing doubles */
    wf(&SG, MAIN, MAIN_W, 15); *srgold(&SG) += 50;
    n = ssx_collect_for_peer(SG.c, 0, buf, sizeof buf);
    {
        static uint8_t fly[1 << 16];
        memcpy(fly, buf, n > 0 ? (size_t)n : 0);
        ssx_rebaseline(SH.c); sr_full(1);
        if (n > 0) CHECK(ssx_apply_from_peer(SH.c, 0, fly, n) == 0, "2c crossing apply");
        sr_pump();
    }
    CHECK(rf(&SH, MAIN, MAIN_W) == 15 && rf(&SG, MAIN, MAIN_W) == 15, "2c in-flight story survives: %u / %u", rf(&SH, MAIN, MAIN_W), rf(&SG, MAIN, MAIN_W));
    CHECK(*srgold(&SH) == 1250, "2c in-flight gold reaches the host once (%d)", *srgold(&SH));

    /* 2d. a lone night: the guest clock is taken as agreed (never sent), the full replaces it, and the
     * scene writes after the night are kept */
    srclk(&SG)[1] = 4; srclk(&SG)[0] = 6;            /* the guest slept: the next day */
    ssx_region_agree(SG.c, SR_CLOCK);
    srclk(&SG)[0] = 8;                               /* SkipToTime(8, ...) after the night */
    ssx_region_agree(SG.c, SR_CLOCK);
    wf(&SG, MAIN, MAIN_W, 16);                       /* the scene AdvanceStoryProgress after it */
    ssx_rebaseline(SH.c); sr_full(1); sr_pump();
    CHECK(srclk(&SG)[1] == 3 && srclk(&SH)[1] == 3, "2d lone night: the host day stays (%u / %u)", srclk(&SG)[1], srclk(&SH)[1]);
    CHECK(rf(&SH, MAIN, MAIN_W) == 16, "2d lone night: the scene story write reaches the host (%u)", rf(&SH, MAIN, MAIN_W));

    /* 3. the host night: a guest delta is held, applied before the morning rebaseline */
    sr_fresh();
    wf(&SH, MAIN, MAIN_W, 9); srbits(&SH)[70] = 0x01; sr_pump();
    wf(&SG, MAIN, MAIN_W, 10); *srgold(&SG) += 300;
    srbits(&SG)[70] |= 0x02;                        /* a flag the guest scene set */
    n = ssx_collect_for_peer(SG.c, 0, buf, sizeof buf);
    CHECK(n > 0 && ssx_defer_from_peer(SH.c, 0, buf, n) == 0 && ssx_deferred_count(SH.c) == 1, "3 held");
    *srgold(&SH) += 100;                             /* the host night: shipping */
    srbits(&SH)[70] = 0;                            /* and its daily clears */
    CHECK(ssx_apply_deferred(SH.c) == 1 && ssx_deferred_count(SH.c) == 0, "3 applied at the morning");
    ssx_rebaseline(SH.c); sr_full(0);                /* host_morning: the guest own night is replaced */
    sr_pump();
    CHECK(rf(&SG, MAIN, MAIN_W) == 10 && rf(&SH, MAIN, MAIN_W) == 10 && *srgold(&SG) == 1400 && *srgold(&SG2) == 1400,
          "3 host night keeps the guest story %u and gold %d", rf(&SG, MAIN, MAIN_W), *srgold(&SG));
    CHECK(srbits(&SH)[70] == 0x02 && srbits(&SG)[70] == 0x02, "3 the guest flag set, the host clear kept (%02X)", srbits(&SG)[70]);
    /* held messages of a guest that resyncs (M_LOADED: leave + join) are dropped, not applied later */
    wf(&SG, MAIN, MAIN_W, 11);
    n = ssx_collect_for_peer(SG.c, 0, buf, sizeof buf);
    ssx_defer_from_peer(SH.c, 0, buf, n);
    ssx_peer_leave(SH.c, 0); ssx_peer_join(SH.c, 0);
    CHECK(ssx_deferred_count(SH.c) == 0 && ssx_apply_deferred(SH.c) == 0, "3 a rejoin drops the held messages");
    CHECK(ssx_defer_from_peer(SH.c, 0, buf, 3) < 0, "3 a short message is not held");

    /* 4. (every-PC scenes paying twice: events.c runs their SUM ops on one PC; nothing in the engine) */

    /* 5. counters (SS_FIELD_SUM, REG_RECIPE_BREAD_NUM): each PC increment counts */
    sr_fresh();
    wf(&SH, BREAD, BREAD_W, 5); sr_pump();
    wf(&SH, BREAD, BREAD_W, 6); wf(&SG, BREAD, BREAD_W, 6);
    sr_g2h(&SG, 0); sr_h2g(&SG, 0); sr_pump();
    CHECK(rf(&SH, BREAD, BREAD_W) == 7 && rf(&SG, BREAD, BREAD_W) == 7 && rf(&SG2, BREAD, BREAD_W) == 7,
          "5a +1 on two PCs in one window: %u (was 6)", rf(&SH, BREAD, BREAD_W));
    wf(&SH, BREAD, BREAD_W, 3); sr_pump();
    wf(&SH, BREAD, BREAD_W, 4); wf(&SG, BREAD, BREAD_W, 5);
    sr_h2g(&SG, 0); sr_g2h(&SG, 0); sr_pump();
    CHECK(rf(&SH, BREAD, BREAD_W) == 6 && rf(&SG, BREAD, BREAD_W) == 6, "5b +1 and +2 from 3: %u (was 4)", rf(&SH, BREAD, BREAD_W));
    wf(&SH, BREAD, BREAD_W, 1); sr_pump();
    wf(&SH, BREAD, BREAD_W, 0); wf(&SG, BREAD, BREAD_W, 0);   /* two loaves sold, one in stock: never below 0 */
    sr_pump();
    CHECK(rf(&SH, BREAD, BREAD_W) == 0 && rf(&SG, BREAD, BREAD_W) == 0, "5c counter clamped at 0: %u", rf(&SH, BREAD, BREAD_W));

    /* 6. own bits stay on their PC: FLG_QUEST_GEN_STOP (334) and a skill talk counter (REG_SKILL_TALK_CLORICA 912) */
    wf(&SG, 334, 1, 1); wf(&SG, 912, 3, 2); wf(&SH, 912, 3, 1); sr_pump();
    CHECK(rf(&SH, 334, 1) == 0 && rf(&SG, 334, 1) == 1, "6 own bit 334 stays on the guest");
    CHECK(rf(&SH, 912, 3) == 1 && rf(&SG, 912, 3) == 2 && rf(&SG2, 912, 3) == 0, "6 skill talk counters per PC (%u / %u / %u)",
          rf(&SH, 912, 3), rf(&SG, 912, 3), rf(&SG2, 912, 3));
    ssx_rebaseline(SH.c); sr_full(1);
    CHECK(rf(&SG, 912, 3) == 2 && rf(&SG, 334, 1) == 1, "6 own bits survive a keep-local full");

    /* 7. daybugs: today's festival REG_FESTA (bit 1196, 5 bits; its last bit 1200 shares byte 150 with the per-PC
     * festival registers 1201..) across the Cooking Contest (16), three nights and the Bean Toss (1): every PC holds
     * a value the host's Day_OnAdvance_EventChecks wrote, never 16 | 1 = 17 (the Handicraft Contest), whatever
     * the guests write around it: the eve's REG_FES_STATUS = 3 (Npc_DispatchPendingOrDateGatedEvent +0x1F95D4),
     * their own FLG_FES_ENTRY / REG_FES_WORK, a held night delta, a keep-local full */
    sr_fresh();
    wf(&SH, 1196, 5, 16); wf(&SH, 1231, 2, 0); sr_pump();
    CHECK(rf(&SG, 1196, 5) == 16, "7 cooking day reaches the guest (%u)", rf(&SG, 1196, 5));
    wf(&SG, 1201, 1, 1); wf(&SG, 1202, 9, 3); sr_pump();                   /* an entrant's own registers */
    for (k = 0; k < 4; k++) {                                               /* nights 6->7, 7->8, 8->9, 9->10 */
        wf(&SG, 1231, 2, 3);                                                /* the eve talk on the guest */
        n = ssx_collect_for_peer(SG.c, 0, buf, sizeof buf);
        if (n > 0) ssx_defer_from_peer(SH.c, 0, buf, n);                    /* held through the host's night */
        wf(&SH, 1196, 5, 0);                                                /* the morning's event checks */
        if (k == 3) wf(&SH, 1196, 5, 1);                                    /* the Bean Toss (ordered) */
        wf(&SH, 1231, 2, k == 2 ? 3 : 0);
        ssx_apply_deferred(SH.c);
        ssx_rebaseline(SH.c);
        sr_full(k & 1);                                                     /* a raw morning or a keep-local full */
        sr_pump();
        CHECK(rf(&SH, 1196, 5) == (k == 3 ? 1u : 0u) && rf(&SG, 1196, 5) == rf(&SH, 1196, 5) && rf(&SG2, 1196, 5) == rf(&SH, 1196, 5),
              "7 night %d: festival %u / %u / %u", k, rf(&SH, 1196, 5), rf(&SG, 1196, 5), rf(&SG2, 1196, 5));
    }
    CHECK(rf(&SG, 1201, 1) == 1 && rf(&SH, 1201, 1) == 0, "7 the guest's own festival entry stays its own");

    /* 8. daybugs: a guest clock a day ahead (its own night ran after the host's morning, or a scene moved it) is
     * not kept over a full once mp.c agrees the clock first: the full's clock wins, the host keeps its day */
    sr_fresh();
    srclk(&SH)[0] = 10; srclk(&SH)[1] = 4; sr_pump();                      /* the host: day 4, 10:00 */
    srclk(&SG)[0] = 6; srclk(&SG)[1] = 5;                                   /* the guest's late night: day 5 */
    ssx_region_agree(SG.c, SR_CLOCK);
    ssx_rebaseline(SH.c); sr_full(1); sr_pump();
    CHECK(srclk(&SG)[1] == 4 && srclk(&SH)[1] == 4, "8 the guest's later day stays out of the world (%u / %u)", srclk(&SG)[1], srclk(&SH)[1]);
    srclk(&SG)[0] = 6; srclk(&SG)[1] = 5;                                   /* without the agree it would reach the host */
    ssx_rebaseline(SH.c); sr_full(1); sr_pump();
    CHECK(srclk(&SH)[1] == 5, "8 (unagreed, the old path: the guest's day reached the host: %u)", srclk(&SH)[1]);

    ssx_destroy(SH.c); ssx_destroy(SG.c); ssx_destroy(SG2.c);
    SH.c = SG.c = SG2.c = NULL;
}

/* ---- desync checks (desync.c, syncguard): a host and a guest engine with a reliable ordered queue each way.
 * The guest hashes its agreed copy, the host compares with its snapshot of that guest, answers and repairs.
 * Silent divergences (a byte changed on one side without the engine knowing) are found and repaired; deltas
 * in flight either way, crossing messages and own bits give no false positive. */
enum { D_OWN, D_BIG, D_PURSE, D_HW4, D_HO, D_REC, D_N };
static const uint8_t k_dOwn[4] = { 0x0F, 0x00, 0x00, 0x80 };      /* own bits: byte 4k low nibble, byte 4k+3 0x80 */
static const ss_field_t k_dFields[] = { { 8, 4, SS_FIELD_VALUE }, { 16, 8, SS_FIELD_SUM } };
static const ss_region_t TD[] = {
    { "own_flags", 0x100, 0, SS_BITS, 0, 0, 0, 1, 0, 0, 64, 1, 0, 4, 0, 0, k_dOwn, k_dFields, 2 },
    SSR_DIRECT("big",   0x200, 2000, SS_HOST_WINS, 0, 0),   /* 4 chunks */
    SSR_DIRECT("purse", 0xA00, 8,    SS_SUM, 4, SSF_CLAMP0),
    SSR_DIRECT("hw4",   0xA10, 16,   SS_HOST_WINS, 4, 0),
    SSR_DIRECT("ho",    0xA30, 8,    SS_HOST_WINS, 0, SSF_HOST_ONLY),
    SSR_DIRECT("rec",   0xA40, 8,    SS_MAX, 1, 0),
};
typedef struct dmsg { struct dmsg *next; int len; uint8_t b[1]; } dmsg;
typedef struct dside {
    uint8_t img[0x1000];
    ss_ctx *c;
    ds_ctx *d;
    dmsg *head, **tail;          /* inbox */
    struct dside *other;
    char log[65536];
    int loglen, toasts, resyncs;
    DsExtras x;
    int gi_ok;
    uint16_t gi_cnt;
    uint32_t gi_xr;
} dside_t;
static dside_t DH, DG;
static uint32_t g_now = 1000;

static void dq_push(dside_t *to, const void *m, int len, int delta)
{
    dmsg *q = (dmsg *)malloc(sizeof *q + (size_t)len + 1);
    if (!q) return;
    q->next = NULL;
    q->len = len + (delta ? 1 : 0);
    if (delta) q->b[0] = 4;   /* M_DELTA */
    memcpy(q->b + (delta ? 1 : 0), m, (size_t)len);
    *to->tail = q;
    to->tail = &q->next;
}
static void d_send(void *u, int player, const void *m, int len) { (void)player; dq_push(((dside_t *)u)->other, m, len, 0); }
static void d_send_repair(void *u, int player, const void *m, int len) { (void)player; dq_push(((dside_t *)u)->other, m, len, 1); }
static void d_log(void *u, const char *line)
{
    dside_t *s = (dside_t *)u;
    int n = (int)strlen(line);
#ifdef SST_VERBOSE
    printf("    [%s] %s\n", s == &DH ? "host" : "guest", line);
#endif
    if (s->loglen + n + 2 < (int)sizeof s->log) { memcpy(s->log + s->loglen, line, (size_t)n); s->loglen += n; s->log[s->loglen++] = '\n'; s->log[s->loglen] = 0; }
}
static void d_toast(void *u, const char *line) { (void)line; ((dside_t *)u)->toasts++; }
static void d_resync(void *u) { ((dside_t *)u)->resyncs++; }
static void d_extras(void *u, DsExtras *x) { *x = ((dside_t *)u)->x; }
static int d_gi(void *u, uint16_t room, uint32_t place, uint16_t *cnt, uint32_t *xr)
{
    dside_t *s = (dside_t *)u;
    (void)room; (void)place;
    if (!s->gi_ok) return -1;
    *cnt = s->gi_cnt;
    *xr = s->gi_xr;
    return 0;
}
static int log_count(dside_t *s, const char *what)
{
    int n = 0;
    const char *p = s->log;
    while ((p = strstr(p, what)) != NULL) { n++; p++; }
    return n;
}
static uint8_t *dm(dside_t *s, int r) { return s->img + TD[r].base_rva; }

static void dside_init(dside_t *s, int host, dside_t *other)
{
    ds_io io;
    memset(s, 0, sizeof *s);
    s->tail = &s->head;
    s->other = other;
    s->c = ssx_create(host, s->img, TD, D_N, NULL, NULL);
    memset(&io, 0, sizeof io);
    io.user = s; io.send = d_send; io.send_repair = d_send_repair; io.log = d_log; io.toast = d_toast;
    io.resync = d_resync; io.extras = d_extras; io.gi_digest = d_gi;
    s->d = dsx_create(s->c, host, &io);
    memset(s->x.owner, -1, sizeof s->x.owner);
}

/* deliver what is queued for s, in order (host_can: the host may compare now) */
static int d_deliver(dside_t *s, int host_can)
{
    dmsg *m;
    int n = 0;
    while ((m = s->head) != NULL) {
        s->head = m->next;
        if (!s->head) s->tail = &s->head;
        if (m->b[0] == 4) CHECK(ssx_apply_from_peer(s->c, 0, m->b + 1, m->len - 1) == 0, "%s applies a world message", s == &DH ? "host" : "guest");
        else dsx_on_message(s->d, s == &DH ? 1 : 0, m->b, m->len, g_now, host_can);
        free(m);
        n++;
    }
    return n;
}
static int d_collect(dside_t *s)
{
    int n = ssx_collect_for_peer(s->c, 0, buf, sizeof buf);
    if (n > 0) dq_push(s->other, buf, n, 1);
    return n > 0;
}
static void d_settle(void)
{
    int k;
    for (k = 0; k < 20; k++) {
        int moved = d_collect(&DG) + d_collect(&DH);
        moved += d_deliver(&DH, 1) + d_deliver(&DG, 1);
        if (!moved) return;
    }
    CHECK(0, "desync harness: no quiescence");
}
/* one check: the guest collects, reports right after, the host answers (and repairs), the guest takes it */
static void d_check(int host_can)
{
    g_now += 1000;
    dsx_tick(DH.d, g_now);
    dsx_tick(DG.d, g_now);
    dsx_check_soon(DG.d, g_now, 0);
    d_collect(&DG);
    CHECK(dsx_guest_after_collect(DG.d, g_now, 1) == 1, "guest sends a report");
    d_deliver(&DH, host_can);
    d_deliver(&DG, 1);
}
static int d_mem_same(void)
{
    int r, ok = 1;
    uint32_t k;
    for (r = 0; r < D_N; r++)
        for (k = 0; k < TD[r].size; k++) {
            uint8_t own = r == D_OWN ? k_dOwn[k % 4] : 0;
            if ((dm(&DH, r)[k] & ~own) != (dm(&DG, r)[k] & ~own)) {
                if (ok) printf("  %s +%u: host %02X guest %02X\n", TD[r].name, k, dm(&DH, r)[k], dm(&DG, r)[k]);
                ok = 0;
            }
        }
    return ok;
}

/* ---- recipes 2026-10-23: the recipe book is the world's. A learned recipe is game flag zone2_base (4096) +
 * 1062 + recipe_no (1..646), bits 5159..5804 of region game_flags (bytes 644..725): CraftData_IsRecipeLearned
 * (+0x47BC0) reads it, CraftData_LearnRecipeTask (+0x75480, the first craft) and the recipe bread scene set it.
 * So a recipe any player learns reaches every player, a late joiner gets the whole book with its full
 * snapshot. Guards: no own bit and no multi-bit field in that range. ---- */
enum { RCP_BIT0 = 4096 + 1062 };
static int rcp(srside_t *s, int no) { int n = RCP_BIT0 + no; return (srbits(s)[n >> 3] >> (n & 7)) & 1; }
static void rcp_learn(srside_t *s, int no) { int n = RCP_BIT0 + no; srbits(s)[n >> 3] |= (uint8_t)(1 << (n & 7)); }

static void test_recipe_book(void)
{
    int k, ok, n;
    for (ok = 1, k = RCP_BIT0 + 1; k <= RCP_BIT0 + 646; k++) ok &= !((k_gameFlagsOwn[k >> 3] >> (k & 7)) & 1);
    CHECK(ok && (RCP_BIT0 + 646) >> 3 < 832, "recipes: bits %d..%d inside game_flags, none an own bit", RCP_BIT0 + 1, RCP_BIT0 + 646);
    for (ok = 1, k = 0; k < GAME_FLAGS_FIELDS; k++)
        ok &= k_gameFlagsFields[k].bit + k_gameFlagsFields[k].width <= RCP_BIT0 + 1 || k_gameFlagsFields[k].bit > RCP_BIT0 + 646;
    CHECK(ok, "recipes: no multi-bit field over the recipe bits");

    sr_fresh();
    rcp_learn(&SH, 646); sr_pump();                                   /* the host's own */
    rcp_learn(&SG, 1); rcp_learn(&SG2, 300); rcp_learn(&SG, 301);     /* one window, 300 / 301 share a byte */
    rcp_learn(&SH, 302);
    sr_g2h(&SG, 0); sr_g2h(&SG2, 1); sr_pump();
    for (ok = 1, k = 0; k < 3; k++) {
        srside_t *s = k == 0 ? &SH : k == 1 ? &SG : &SG2;
        ok &= rcp(s, 1) && rcp(s, 300) && rcp(s, 301) && rcp(s, 302) && rcp(s, 646) && !rcp(s, 2);
    }
    CHECK(ok, "recipes: every player has the union (1, 300, 301, 302, 646)");
    /* a late joiner (or a rejoin): the full snapshot is the whole book */
    ssx_peer_leave(SH.c, 1);
    srside_init(&SG2, 0);
    rcp_learn(&SG2, 5);                                               /* its own world's recipe: not in this world */
    ssx_peer_join(SH.c, 1);
    n = ssx_full_snapshot_for_peer(SH.c, 1, buf, sizeof buf);
    CHECK(n > 0 && ssx_apply_from_peer(SG2.c, 0, buf, n) == 0, "recipes: late join");
    sr_pump();
    CHECK(rcp(&SG2, 1) && rcp(&SG2, 300) && rcp(&SG2, 302) && rcp(&SG2, 646) && !rcp(&SG2, 5) && !rcp(&SH, 5),
          "recipes: the late joiner has the world's book");
    rcp_learn(&SG2, 7); sr_pump();
    CHECK(rcp(&SH, 7) && rcp(&SG, 7), "recipes: the late joiner's new recipe reaches everyone");
}

static void test_desync(void)
{
    const ds_stats *hs, *gs;
    uint32_t mism, rep, k, cmp;
    int n;
    dside_init(&DH, 1, &DG);
    dside_init(&DG, 0, &DH);
    CHECK(DH.c && DG.c && DH.d && DG.d, "desync create");
    hs = dsx_stats(DH.d);
    gs = dsx_stats(DG.d);
    for (k = 0; k < 2000; k++) dm(&DH, D_BIG)[k] = (uint8_t)(k * 7);
    for (k = 0; k < 64; k++) { dm(&DH, D_OWN)[k] = (uint8_t)(0x5A + k); dm(&DG, D_OWN)[k] = (uint8_t)(0xA5 - k); }
    ((int32_t *)dm(&DH, D_PURSE))[0] = 500;
    memset(dm(&DH, D_HO), 3, 8);
    memset(dm(&DG, D_BIG), 0xEE, 2000);   /* guest garbage before the join */
    /* join */
    ssx_peer_join(DH.c, 0);
    n = ssx_full_snapshot_for_peer(DH.c, 0, buf, sizeof buf);
    CHECK(n > 0 && ssx_apply_from_peer(DG.c, 0, buf, n) == 0, "desync: join");
    d_settle();
    CHECK(d_mem_same(), "desync: equal after the join");

    /* a. clean: every region compared, nothing differs; own bits differ on purpose (k_dOwn) */
    dm(&DH, D_OWN)[0] ^= 0x0F; dm(&DG, D_OWN)[3] ^= 0x80; dm(&DH, D_OWN)[7] ^= 0x80;   /* own bits only */
    d_settle();
    d_check(1);
    CHECK(hs->compared == D_N && hs->mismatches == 0 && gs->results == 1, "desync a: clean (compared %u, mism %u, results %u)",
          hs->compared, hs->mismatches, gs->results);
    CHECK(log_count(&DG, "agree with the host") == 1, "desync a: the clean check is logged");

    /* b. in flight both ways: host deltas not delivered yet, guest deltas crossing them, a field mid-merge */
    dm(&DH, D_BIG)[700] ^= 0x11;
    ((int32_t *)dm(&DH, D_PURSE))[1] += 9;
    d_collect(&DH);                             /* host -> guest in flight */
    dm(&DG, D_REC)[2] = 200;
    dm(&DG, D_HW4)[4] ^= 0x01;
    dm(&DG, D_OWN)[1] ^= 0x55;                  /* the VALUE field at bits 8..11 changes (bits 12..15 too) */
    ((int32_t *)dm(&DG, D_PURSE))[0] -= 20;
    g_now += 1000;
    dsx_check_soon(DG.d, g_now, 0);
    d_collect(&DG);                              /* guest -> host, crossing the host's message (its ack is older) */
    CHECK(dsx_guest_after_collect(DG.d, g_now, 1) == 1, "desync b: report");
    mism = hs->mismatches;
    cmp = hs->compared;
    d_deliver(&DH, 1);                           /* the guest's delta, then its report */
    CHECK(hs->mismatches == mism, "desync b: no false positive with deltas in flight (%u)", hs->mismatches - mism);
    CHECK(hs->compared - cmp < D_N && hs->skipped > 0, "desync b: the regions in flight were skipped (compared %u)", hs->compared - cmp);
    d_settle();
    CHECK(d_mem_same(), "desync b: equal after the deltas");
    d_check(1);
    CHECK(hs->mismatches == mism, "desync b: clean afterwards");
    /* b2. the guest's own delta ahead of its report, no host message crossing it: compared, equal */
    dm(&DG, D_REC)[3] = 201;
    dm(&DG, D_OWN)[5] ^= 0x22;
    cmp = hs->compared;
    d_check(1);
    CHECK(hs->compared - cmp == D_N && hs->mismatches == mism, "desync b2: compared %u, mism %u", hs->compared - cmp, hs->mismatches - mism);

    /* c. a silent divergence on the guest: found in the right chunk, repaired, verified */
    CHECK(ssx_debug_poke(DG.c, D_BIG, 1234, 0x40), "desync c: poke");
    CHECK(dm(&DG, D_BIG)[1234] != dm(&DH, D_BIG)[1234], "desync c: memory differs");
    d_settle();                                  /* the engine sees no change: nothing moves */
    CHECK(dm(&DG, D_BIG)[1234] != dm(&DH, D_BIG)[1234], "desync c: the engine did not notice");
    mism = hs->mismatches; rep = hs->repairs;
    d_check(1);
    CHECK(hs->mismatches == mism + 1 && hs->repairs == rep + 1, "desync c: found and repaired (%u, %u)", hs->mismatches - mism, hs->repairs - rep);
    CHECK(dm(&DG, D_BIG)[1234] == dm(&DH, D_BIG)[1234], "desync c: repaired byte");
    CHECK(log_count(&DH, "big +0x400..+0x5FF (512 B) differs") == 1, "desync c: host log names the chunk");
    CHECK(log_count(&DG, "+0x4D2 (1 B): host") == 1, "desync c: guest log has both values");
    CHECK(DG.toasts == 1 && DH.toasts == 1, "desync c: one toast each (%d %d)", DG.toasts, DH.toasts);
    d_settle();
    CHECK(d_mem_same(), "desync c: equal");
    g_now += 9000;                               /* the verify check */
    d_check(1);
    CHECK(hs->mismatches == mism + 1 && log_count(&DG, "in sync again") == 1, "desync c: verified");

    /* d. a silent divergence on the host (its memory and snapshot), in the bit region beside own bits */
    CHECK(ssx_debug_poke(DH.c, D_OWN, 2, 0x81), "desync d: poke");
    CHECK(!ssx_debug_poke(DH.c, D_OWN, 0, 0x0F), "desync d: own bits are never poked");
    mism = hs->mismatches;
    g_now += 11000;
    d_check(1);
    CHECK(hs->mismatches == mism + 1, "desync d: found");
    d_settle();
    CHECK(d_mem_same(), "desync d: repaired");

    /* e. a repair keeps this PC's change that was not sent yet (HW byte in the chunk, the purse's spend) */
    CHECK(ssx_debug_poke(DG.c, D_BIG, 100, 0x01), "desync e: poke");
    ((int32_t *)dm(&DG, D_PURSE))[0] += 50;
    ssx_region_agree(DG.c, D_PURSE);             /* silently: the purse is 50 higher here only */
    g_now += 11000;
    dsx_check_soon(DG.d, g_now, 0);
    d_collect(&DG);
    CHECK(dsx_guest_after_collect(DG.d, g_now, 1) == 1, "desync e: report");
    mism = hs->mismatches;
    d_deliver(&DH, 1);                           /* host: two ranges, repair queued for the guest */
    CHECK(hs->mismatches == mism + 2, "desync e: two ranges (%u)", hs->mismatches - mism);
    dm(&DG, D_BIG)[110] = 0x77;                  /* the guest's game changes a byte of that chunk meanwhile */
    ((int32_t *)dm(&DG, D_PURSE))[0] -= 10;      /* and spends 10 */
    d_deliver(&DG, 1);                           /* result, then the repair */
    CHECK(dm(&DG, D_BIG)[100] == dm(&DH, D_BIG)[100], "desync e: diverged byte repaired");
    CHECK(dm(&DG, D_BIG)[110] == 0x77, "desync e: the unsent change stays");
    CHECK(((int32_t *)dm(&DG, D_PURSE))[0] == ((int32_t *)dm(&DH, D_PURSE))[0] - 10, "desync e: purse = host's - the spend (%d %d)",
          ((int32_t *)dm(&DG, D_PURSE))[0], ((int32_t *)dm(&DH, D_PURSE))[0]);
    d_settle();
    CHECK(d_mem_same() && dm(&DH, D_BIG)[110] == 0x77, "desync e: the change reached the host");

    /* f. rate limit: a second divergence within 10 s of a repair waits, then is repaired */
    CHECK(ssx_debug_poke(DG.c, D_REC, 5, 0x02), "desync f: poke");
    g_now += 2000;
    rep = hs->repairs;
    d_check(1);
    CHECK(hs->repairs == rep && hs->limited == 1, "desync f: held back (%u, %u)", hs->repairs - rep, hs->limited);
    g_now += 11000;
    d_check(1);
    CHECK(hs->repairs == rep + 1, "desync f: repaired after the gap");
    d_settle();
    CHECK(d_mem_same(), "desync f: equal");

    /* g. a region that keeps diverging is logged loudly once */
    for (k = 0; k < 3; k++) {
        CHECK(ssx_debug_poke(DG.c, D_HW4, 8, 0x10), "desync g: poke %u", k);
        g_now += 11000;
        d_check(1);
        d_settle();
    }
    CHECK(log_count(&DH, "BUG SIGNAL") == 1 && log_count(&DH, "hw4 keeps diverging") == 1, "desync g: loud once");
    CHECK(d_mem_same(), "desync g: equal");

    /* h. the host busy (night, held messages): nothing compared, the guest tries again */
    mism = hs->mismatches;
    cmp = hs->compared;
    d_check(0);
    CHECK(hs->busy == 1 && gs->busy == 1 && hs->compared == cmp, "desync h: busy");

    /* i. a paused region is not reported, nor right after the pause */
    ssx_set_region_paused(DG.c, D_REC, 1);
    d_check(1);
    ssx_set_region_paused(DG.c, D_REC, 0);
    cmp = hs->compared;
    d_check(1);
    CHECK(hs->compared - cmp == D_N - 1, "desync i: cooling after the pause (%u)", hs->compared - cmp);
    g_now += 11000;
    cmp = hs->compared;
    d_check(1);
    CHECK(hs->compared - cmp == D_N, "desync i: compared again (%u)", hs->compared - cmp);
    CHECK(hs->mismatches == mism, "desync i: no false positive");

    /* j. non-region facts: two authorities on one place, two reports in a row: logged once */
    DH.x.valid = DG.x.valid = 1;
    DH.x.room = DG.x.room = 12;
    DH.x.role = DG.x.role = 1;
    DH.x.owner[5] = 1; DG.x.owner[5] = 1;            /* agree (the guest's scene seen on the host) */
    DG.x.gi_ok = 1; DG.x.gi_count = 3; DG.x.gi_xor = 0x1234;
    DH.gi_ok = 1; DH.gi_cnt = 3; DH.gi_xr = 0x1234;
    g_now += 11000;
    d_check(1);
    CHECK(hs->extra_mismatches == 0, "desync j: not after one report");
    g_now += 11000;
    d_check(1);
    CHECK(hs->extra_mismatches == 1 && log_count(&DH, "monster roles disagree") == 1, "desync j: logged (%u)", hs->extra_mismatches);
    DG.x.role = 2; DG.x.stream_from = 0;             /* fixed: the guest mirrors the host */
    DH.gi_cnt = 4;                                   /* the host lists one more item */
    g_now += 11000;
    d_check(1);
    g_now += 11000;
    d_check(1);
    CHECK(log_count(&DH, "monster roles agree again") == 1 && log_count(&DH, "ground items on room 12") == 1,
          "desync j: roles agree, ground items logged");
    CHECK(hs->mismatches == mism, "desync j: regions still clean");

    /* k. repair arguments: refused whole (bad range, too small a buffer), nothing changed */
    {
        uint32_t bad[3] = { D_BIG, 1999, 2 }, ok[3] = { D_BIG, 0, 512 };
        uint8_t small[64];
        uint32_t v = ssx_snap_version(DH.c, 0, D_BIG);
        CHECK(ssx_repair_for_peer(DH.c, 0, bad, 1, buf, sizeof buf) == -1, "desync k: out of range");
        CHECK(ssx_repair_for_peer(DH.c, 0, ok, 1, small, sizeof small) == -1, "desync k: too small");
        CHECK(ssx_snap_version(DH.c, 0, D_BIG) == v, "desync k: nothing changed");
        CHECK(ssx_repair_for_peer(DG.c, 0, ok, 1, buf, sizeof buf) == -1, "desync k: guests never repair");
    }
    printf("desync: host compared %u skipped %u, %u ranges differed, %u repairs, %u limited, %u busy\n",
           hs->compared, hs->skipped, hs->mismatches, hs->repairs, hs->limited, hs->busy);
    dsx_destroy(DH.d); dsx_destroy(DG.d);
    ssx_destroy(DH.c); ssx_destroy(DG.c);
    while (DH.head) { dmsg *m = DH.head; DH.head = m->next; free(m); }
    while (DG.head) { dmsg *m = DG.head; DG.head = m->next; free(m); }
}

int main(void)
{
    int n, before;
    side_init(&H, "host", 1, 0x11);
    side_init(&G1, "g1", 0, 0x22);
    side_init(&G2, "g2", 0, 0x33);
    CHECK(H.c && G1.c && G2.c, "create");
    seed_world(&H, 1);
    seed_world(&G1, 9);
    seed_world(&G2, 5);

    /* 1. join: full snapshot makes both guests equal to the host */
    join(&G1, 0);
    join(&G2, 1);
    CHECK(all_same("after join"), "join convergence");
    CHECK(pump() == 0, "nothing to send right after join");
    CHECK(*(uint8_t **)(slot(&G1, 3) + 32) == G1.page, "slot back-pointer untouched");
    CHECK(slot(&G1, 3)[28] == 0x22, "slot flags untouched");

    /* 2. host edit reaches both guests, no echo back */
    slot(&H, 2)[0] = 0xAB;
    n = ssx_collect_for_peer(H.c, 0, buf, sizeof buf);
    CHECK(n > 0, "host delta");
    ssx_apply_from_peer(G1.c, 0, buf, n);
    CHECK(slot(&G1, 2)[0] == 0xAB, "G1 got host edit");
    CHECK(ssx_collect_for_peer(G1.c, 0, buf, sizeof buf) == 0, "no echo from G1");
    pump();
    CHECK(all_same("host edit"), "host edit convergence");

    /* 3. guest edit: host applies, does not echo to G1, rebroadcasts to G2 */
    slot(&G1, 5)[10] = 0x5A;
    n = ssx_collect_for_peer(G1.c, 0, buf, sizeof buf);
    CHECK(n > 0, "guest delta");
    ssx_apply_from_peer(H.c, 0, buf, n);
    CHECK(slot(&H, 5)[10] == 0x5A, "host got guest edit");
    CHECK(ssx_collect_for_peer(H.c, 0, buf, sizeof buf) == 0, "no echo to origin");
    n = ssx_collect_for_peer(H.c, 1, buf, sizeof buf);
    CHECK(n > 0, "rebroadcast to G2");
    ssx_apply_from_peer(G2.c, 0, buf, n);
    CHECK(slot(&G2, 5)[10] == 0x5A, "G2 got G1 edit");
    CHECK(pump() == 0, "quiet after rebroadcast");
    CHECK(all_same("guest edit"), "guest edit convergence");

    /* 4. same byte edited by host and G1 in the same window: host wins */
    slot(&H, 7)[0] = 0x01;
    slot(&G1, 7)[0] = 0x02;
    before = (int)ssx_stats(H.c)->conflicts;
    pump();
    CHECK(slot(&G1, 7)[0] == 0x01 && slot(&G2, 7)[0] == 0x01, "host value won");
    CHECK((int)ssx_stats(H.c)->conflicts > before, "conflict counted");
    CHECK(all_same("conflict"), "conflict convergence");

    /* 5. gold: everybody spends/earns at once, deltas add up */
    gold(&H)[0] -= 100;
    gold(&G1)[0] -= 50;
    gold(&G2)[0] += 30;
    gold(&G1)[1] += 7;      /* lumber */
    pump();
    CHECK(gold(&H)[0] == 880 && gold(&G1)[0] == 880 && gold(&G2)[0] == 880,
          "gold %d %d %d (want 880)", gold(&H)[0], gold(&G1)[0], gold(&G2)[0]);
    CHECK(gold(&G2)[1] == 57, "lumber %d", gold(&G2)[1]);
    CHECK(all_same("gold"), "gold convergence");

    /* 5b. overspending: memory stops at 0 everywhere, the 20 overspent stay owed on every PC */
    gold(&H)[2] -= 40;
    gold(&G1)[2] -= 40;      /* 60 - 80 < 0 */
    pump();
    CHECK(gold(&H)[2] == 0 && gold(&G1)[2] == 0 && gold(&G2)[2] == 0,
          "clamp %d %d %d", gold(&H)[2], gold(&G1)[2], gold(&G2)[2]);
    CHECK(ssx_region_deficit(H.c, R_WALLET, 8) == 20 && ssx_region_deficit(G1.c, R_WALLET, 8) == 20
          && ssx_region_deficit(G2.c, R_WALLET, 8) == 20, "deficit %u %u %u", ssx_region_deficit(H.c, R_WALLET, 8),
          ssx_region_deficit(G1.c, R_WALLET, 8), ssx_region_deficit(G2.c, R_WALLET, 8));
    CHECK(ssx_region_deficit(H.c, R_WALLET, 0) == 0, "other elements owe nothing");
    /* the next earnings pay it back: G2 earns 30, 20 of it goes to the debt */
    gold(&G2)[2] += 30;
    pump();
    CHECK(gold(&H)[2] == 10 && gold(&G1)[2] == 10 && gold(&G2)[2] == 10,
          "repaid %d %d %d", gold(&H)[2], gold(&G1)[2], gold(&G2)[2]);
    CHECK(!ssx_region_deficit(H.c, R_WALLET, 8) && !ssx_region_deficit(G1.c, R_WALLET, 8)
          && !ssx_region_deficit(G2.c, R_WALLET, 8), "deficit cleared");
    CHECK(all_same("overdraft"), "overdraft convergence");

    /* 5c. the host's spending crosses a guest's: the guest's memory must not wrap (it read as ~4.29e9,
     * and the game's own cap then turned it into 2e9 gold) */
    {
        int n1, n2, k;
        gold(&H)[3] -= 50;       /* 70 -> 20 */
        gold(&G1)[3] -= 60;      /* 70 -> 10 */
        n1 = ssx_collect_for_peer(G1.c, 0, buf, sizeof buf);
        CHECK(n1 > 0, "G1 delta");
        {
            static uint8_t b2[1 << 12];
            n2 = ssx_collect_for_peer(H.c, 0, b2, sizeof b2);
            CHECK(n2 > 0, "host delta");
            ssx_apply_from_peer(H.c, 0, buf, n1);     /* crossing: each applies the other's */
            ssx_apply_from_peer(G1.c, 0, b2, n2);
        }
        CHECK(gold(&G1)[3] == 0 && gold(&H)[3] == 0, "crossed overspend %d %d", gold(&G1)[3], gold(&H)[3]);
        for (k = 0; k < 6; k++) {
            round_trip();
            CHECK(gold(&G1)[3] >= 0 && gold(&G1)[3] <= 70 && gold(&G2)[3] >= 0 && gold(&G2)[3] <= 70,
                  "no wrap %d %d", gold(&G1)[3], gold(&G2)[3]);
        }
        pump();
        CHECK(ssx_region_deficit(H.c, R_WALLET, 12) == 40 && ssx_region_deficit(G1.c, R_WALLET, 12) == 40
              && ssx_region_deficit(G2.c, R_WALLET, 12) == 40, "crossed deficit %u %u %u",
              ssx_region_deficit(H.c, R_WALLET, 12), ssx_region_deficit(G1.c, R_WALLET, 12), ssx_region_deficit(G2.c, R_WALLET, 12));
        /* a guest spends nothing more (its memory is 0); the host earns 100: 60 left everywhere */
        gold(&H)[3] += 100;
        pump();
        CHECK(gold(&H)[3] == 60 && gold(&G1)[3] == 60 && gold(&G2)[3] == 60,
              "after earning %d %d %d", gold(&H)[3], gold(&G1)[3], gold(&G2)[3]);
        CHECK(all_same("crossed overdraft"), "crossed overdraft convergence");
    }

    /* 6. flags: different bits of one byte set/cleared at once all survive */
    H.flags[16 + 4] = 0x00;
    pump();
    H.flags[16 + 4] |= 0x01;
    G1.flags[16 + 4] |= 0x02;
    G2.flags[16 + 4] |= 0x80;
    G2.flags[16 + 9] &= (uint8_t)~0x04;   /* a clear */
    {
        uint8_t want9 = (uint8_t)(H.flags[16 + 9] & ~0x04);
        pump();
        CHECK(H.flags[16 + 4] == 0x83 && G1.flags[16 + 4] == 0x83 && G2.flags[16 + 4] == 0x83,
              "flag merge %02X %02X %02X", H.flags[16 + 4], G1.flags[16 + 4], G2.flags[16 + 4]);
        CHECK(H.flags[16 + 9] == want9, "flag clear propagated");
    }
    CHECK(all_same("flags"), "flags convergence");

    /* 7. clock: the later time wins, through the write hook */
    clk(&H)[0] = 7;               /* host 10:07 */
    clk(&G1)[0] = 9;              /* G1 10:09 */
    H.hook_calls = 0;
    pump();
    CHECK(clk(&H)[0] == 9 && clk(&G2)[0] == 9, "clock max %u %u", clk(&H)[0], clk(&G2)[0]);
    CHECK(H.hook_calls > 0, "clock write went through the hook");
    clk(&G2)[0] = 0; clk(&G2)[1] = 11;   /* G2 11:00 beats 10:09 (hour is more significant) */
    pump();
    CHECK(clk(&H)[1] == 11 && clk(&H)[0] == 0 && clk(&G1)[1] == 11, "clock lex");
    clk(&G1)[0] = 1; clk(&G1)[1] = 6;    /* an earlier time never wins */
    pump();
    CHECK(clk(&H)[1] == 11 && clk(&G1)[1] == 11 && clk(&G1)[0] == 0, "clock never runs back");
    CHECK(all_same("clock"), "clock convergence");

    /* 8. host-only: a guest's local change is reverted, host ignores it */
    memset(G1.weather + 0x38, 0x77, 4);
    pump();
    CHECK(G1.weather[0x38] == H.weather[0x38] && H.weather[0x38] != 0x77, "host-only enforced");
    memset(H.weather + 0x38, 0x42, 4);
    pump();
    CHECK(G1.weather[0x38] == 0x42 && G2.weather[0x38] == 0x42, "host-only from host");

    /* 9. boss max */
    G2.img[0x700] = 9; H.img[0x700] = 4; G1.img[0x701] = 3;
    pump();
    CHECK(H.img[0x700] == 9 && G1.img[0x700] == 9 && H.img[0x701] == 3, "boss max");

    /* 10. crossing messages on one byte converge (host accepts, echoes back) */
    slot(&H, 1)[3] = 0x10;
    n = ssx_collect_for_peer(H.c, 0, buf, sizeof buf);   /* M1 host->G1 in flight */
    {
        static uint8_t m2[1 << 12];
        int n2;
        slot(&G1, 1)[3] = 0x20;
        n2 = ssx_collect_for_peer(G1.c, 0, m2, sizeof m2);   /* M2 G1->host, crossing M1 */
        ssx_apply_from_peer(G1.c, 0, buf, n);                 /* G1 now has 0x10 */
        before = (int)ssx_stats(H.c)->echoes;
        ssx_apply_from_peer(H.c, 0, m2, n2);                  /* host: accepts 0x20, crossing */
        CHECK((int)ssx_stats(H.c)->echoes == before + 1, "crossing detected");
    }
    pump();
    CHECK(slot(&H, 1)[3] == slot(&G1, 1)[3] && slot(&G2, 1)[3] == slot(&H, 1)[3], "crossing converged");
    CHECK(all_same("crossing"), "crossing convergence");

    /* 11. NULL block on a guest: skipped without a crash, others still sync */
    setptr(G2.farm + 72 + 8 * 1, NULL);
    memset(H.field[1] + 64, 0xEE, 12);
    memset(H.field[2], 0xDD, 12);
    pump();
    CHECK(G1.field[1][64] == 0xEE && G2.field[2][0] == 0xDD, "other blocks still sync");
    setptr(G2.farm + 72 + 8 * 1, G2.field[1]);    /* block comes back: guest asks for a full */
    ssx_collect_for_peer(G2.c, 0, buf, sizeof buf);
    CHECK(ssx_need_full(G2.c), "re-bound block requests a full snapshot");
    n = ssx_full_snapshot_for_peer(H.c, 1, buf, sizeof buf);
    ssx_apply_from_peer(G2.c, 0, buf, n);
    CHECK(all_same("rebind"), "rebind convergence");

    /* 12. whole region pointer NULL (world object gone) */
    setptr(G1.img + 0x300, NULL);
    slot(&H, 0)[0] = 0x99;
    pump();
    CHECK(slot(&G2, 0)[0] == 0x99, "G2 got box edit while G1's box is gone");
    setptr(G1.img + 0x300, G1.itemdb);
    pump();
    if (ssx_need_full(G1.c)) {
        n = ssx_full_snapshot_for_peer(H.c, 0, buf, sizeof buf);
        ssx_apply_from_peer(G1.c, 0, buf, n);
    }
    CHECK(all_same("null region"), "null region convergence");

    /* 13. world not ready: no reads, received data dropped and a full requested */
    G1.ready = 0;
    CHECK(ssx_collect_for_peer(G1.c, 0, buf, sizeof buf) == 0, "no collect while not ready");
    slot(&H, 4)[0] = 0x44;
    n = ssx_collect_for_peer(H.c, 0, buf, sizeof buf);
    ssx_apply_from_peer(G1.c, 0, buf, n);
    CHECK(slot(&G1, 4)[0] != 0x44 && ssx_need_full(G1.c), "dropped while not ready");
    G1.ready = 1;
    n = ssx_full_snapshot_for_peer(H.c, 0, buf, sizeof buf);
    ssx_apply_from_peer(G1.c, 0, buf, n);
    pump();
    CHECK(all_same("not ready"), "not-ready convergence");

    /* 14. day change: every PC rolls its own day, the host's full snapshot wins everywhere */
    seed_world(&G1, 31); seed_world(&G2, 77); gold(&H)[0] += 5000; gold(&G1)[0] += 5000;
    ssx_rebaseline(G1.c); ssx_rebaseline(G2.c);       /* guests: local day-change results are not changes */
    ssx_rebaseline(H.c);
    n = ssx_full_snapshot_for_peer(H.c, 0, buf, sizeof buf); ssx_apply_from_peer(G1.c, 0, buf, n);
    n = ssx_full_snapshot_for_peer(H.c, 1, buf, sizeof buf); ssx_apply_from_peer(G2.c, 0, buf, n);
    CHECK(all_same("day change"), "day-change convergence");
    CHECK(pump() == 0, "quiet after the day-change snapshot");

    /* 15. malformed messages are rejected without touching memory */
    {
        uint8_t bad[32] = { SS_WIRE_VERSION, 0, 0, 0, 0, 0, R_BOX, 0, 0x05, 0x40 };   /* runs past end */
        uint8_t snapshot = slot(&H, 0)[5];
        CHECK(ssx_apply_from_peer(H.c, 0, bad, 10) < 0, "truncated run rejected");
        bad[0] = 99;
        CHECK(ssx_apply_from_peer(H.c, 0, bad, 6) < 0, "bad version rejected");
        bad[0] = SS_WIRE_VERSION; bad[6] = 0x40;
        CHECK(ssx_apply_from_peer(H.c, 0, bad, 10) < 0, "bad region rejected");
        bad[6] = R_WALLET; bad[7] = 0; bad[8] = 1; bad[9] = 4;   /* misaligned SUM run */
        CHECK(ssx_apply_from_peer(H.c, 0, bad, 14) < 0, "misaligned run rejected");
        CHECK(slot(&H, 0)[5] == snapshot, "memory untouched");
    }

    /* 16. a small output buffer splits big changes across messages */
    {
        static uint8_t small[64];
        int msgs = 0, k;
        for (k = 0; k < 10; k++) memset(slot(&H, k), 0x60 + k, 28);
        while ((n = ssx_collect_for_peer(H.c, 0, small, sizeof small)) > 0) {
            msgs++;
            ssx_apply_from_peer(G1.c, 0, small, n);
            if (msgs > 100) break;
        }
        CHECK(msgs > 1, "split into %d messages", msgs);
        pump();
        CHECK(all_same("split"), "split convergence");
    }

    /* 16b. rejoin: G1 leaves (its world goes back to the title) and joins again, twice. The host's
     * message count for it keeps running across the leave, the new full restarts G1's count there,
     * so nothing afterwards is taken for a crossing message. */
    {
        int cycle;
        for (cycle = 0; cycle < 2; cycle++) {
            int echoes, conflicts;
            ssx_peer_leave(H.c, 0);
            ssx_reset(G1.c);
            CHECK(ssx_collect_for_peer(H.c, 0, buf, sizeof buf) < 0, "no deltas for a guest that left");
            slot(&H, 8)[0] = (uint8_t)(0x70 + cycle);          /* changes while G1 is away */
            seed_world(&G1, 55 + cycle);                       /* G1's own world in the meantime */
            pump();
            join(&G1, 0);
            CHECK(all_same("rejoin"), "rejoin convergence (cycle %d)", cycle);
            echoes = (int)ssx_stats(H.c)->echoes;
            conflicts = (int)ssx_stats(H.c)->conflicts;
            slot(&H, 8)[1] = (uint8_t)(0x80 + cycle);          /* host delta, applied by G1 ... */
            pump();
            slot(&G1, 8)[2] = (uint8_t)(0x90 + cycle);         /* ... before G1's own edit */
            gold(&G1)[3] += 1;
            pump();
            CHECK((int)ssx_stats(H.c)->echoes == echoes, "rejoin: no crossing (%u echoes, had %d)", ssx_stats(H.c)->echoes, echoes);
            CHECK((int)ssx_stats(H.c)->conflicts == conflicts, "rejoin: no conflict");
            CHECK(slot(&H, 8)[2] == 0x90 + cycle && slot(&G2, 8)[2] == 0x90 + cycle, "rejoin: G1's edit accepted");
            CHECK(all_same("after rejoin"), "after-rejoin convergence (cycle %d)", cycle);
        }
    }

    /* 16c. a full snapshot while a region is paused on the guest (scene weather, mp.c): the guest keeps
     * its own value and sends nothing for it, the rest of the full applies, and when the pause ends the
     * guest goes back to the host's value from that full. */
    {
        uint32_t restored;
        ssx_set_region_paused(G1.c, R_WEATHER, 1);
        memset(G1.weather + 0x38, 0x5C, 4);                   /* the scene's weather on G1 */
        memset(H.weather + 0x38, 0x24, 4);
        pump();
        CHECK(G1.weather[0x38] == 0x5C && G2.weather[0x38] == 0x24, "paused: G1 keeps its scene weather");
        ssx_peer_leave(H.c, 0);
        ssx_reset(G1.c);
        slot(&H, 9)[0] = 0x3C;
        join(&G1, 0);                                          /* the full arrives during the scene */
        CHECK(G1.weather[0x38] == 0x5C, "paused: a full leaves the paused region alone");
        CHECK(slot(&G1, 9)[0] == 0x3C, "paused: the rest of the full applies");
        restored = ssx_stats(G1.c)->restored;
        CHECK(ssx_collect_for_peer(G1.c, 0, buf, sizeof buf) == 0, "paused: G1 sends nothing");
        pump();                                                /* slot 9 still goes to G2 */
        CHECK(G1.weather[0x38] == 0x5C && ssx_stats(G1.c)->restored == restored, "paused: not restored");
        ssx_set_region_paused(G1.c, R_WEATHER, 0);
        pump();
        CHECK(G1.weather[0x38] == 0x24 && ssx_stats(G1.c)->restored > restored, "unpaused: the host's weather is back");
        CHECK(all_same("pause"), "pause convergence");
    }

    /* 16d. a box held through a resync (locks.c pause_tick): the guest edits the box while unsynced,
     * the full only becomes the baseline of the paused box region, and the edit reaches the host and
     * the other guest once the pause ends. */
    {
        uint8_t mine[28];
        ssx_set_region_paused(G1.c, R_BOX, 1);
        ssx_peer_leave(H.c, 0);
        ssx_reset(G1.c);
        slot(&G1, 4)[0] ^= 0x5A;                              /* taken out / put in while resyncing */
        slot(&G1, 4)[1] = 0x11;
        memcpy(mine, slot(&G1, 4), sizeof mine);
        join(&G1, 0);
        CHECK(!memcmp(slot(&G1, 4), mine, sizeof mine), "held box: the full leaves the guest's edit");
        CHECK(memcmp(slot(&H, 4), mine, sizeof mine), "held box: the host does not have it yet");
        ssx_set_region_paused(G1.c, R_BOX, 0);
        pump();
        CHECK(!memcmp(slot(&H, 4), mine, sizeof mine) && !memcmp(slot(&G2, 4), mine, sizeof mine),
              "held box: the edit reaches the host and G2");
        CHECK(all_same("held box"), "held box convergence");
    }

    /* 17. the real catalogue validates and runs on a fake image */
    {
        size_t sz = 0xEA0000;
        uint8_t *ia = (uint8_t *)calloc(1, sz), *ib = (uint8_t *)calloc(1, sz);
        ss_ctx *a, *b;
        int i;
        uint32_t total = 0;
        a = ssx_create(1, ia, g_state_regions, STATE_REGION_COUNT, NULL, NULL);
        b = ssx_create(0, ib, g_state_regions, STATE_REGION_COUNT, NULL, NULL);
        CHECK(a && b, "real table validates");
        if (a && b) {
            int fs = ssx_full_size(a);
            uint8_t *big = (uint8_t *)malloc((size_t)fs);
            for (i = 0; i < STATE_REGION_COUNT; i++) total += ssx_region_bytes(a, i);
            printf("catalogue: %d regions, %u bytes\n", STATE_REGION_COUNT, total);
            ssx_peer_join(a, 0);
            *(int32_t *)(ia + 0xE94FA0) = 12345;
            CHECK(ssx_full_snapshot_for_peer(a, 0, buf, 100) == -fs, "too-small buffer reports the size");
            n = ssx_full_snapshot_for_peer(a, 0, big, fs);
            printf("real full snapshot: %d bytes (heap regions absent), bound %d\n", n, fs);
            CHECK(n > 0, "real full snapshot");
            ssx_apply_from_peer(b, 0, big, n);
            free(big);
            CHECK(*(int32_t *)(ib + 0xE94FA0) == 12345, "real gold via full");
            *(int32_t *)(ib + 0xE94FA0) -= 345;
            *(int32_t *)(ia + 0xE94FA0) += 1000;
            n = ssx_collect_for_peer(b, 0, buf, sizeof buf);
            ssx_apply_from_peer(a, 0, buf, n);
            n = ssx_collect_for_peer(a, 0, buf, sizeof buf);
            ssx_apply_from_peer(b, 0, buf, n);
            CHECK(*(int32_t *)(ia + 0xE94FA0) == 13000 && *(int32_t *)(ib + 0xE94FA0) == 13000,
                  "real gold sum %d %d", *(int32_t *)(ia + 0xE94FA0), *(int32_t *)(ib + 0xE94FA0));
        }
        ssx_destroy(a); ssx_destroy(b);
        free(ia); free(ib);
    }

    test_own_bits();
    test_hw_units();
    test_scene_results();
    test_recipe_book();
    test_desync();

    /* global API smoke test */
    {
        static uint8_t img[0x1000];
        CHECK(ss_init(0, img, T, R_N, NULL, NULL), "ss_init");
        CHECK(ss_need_full(), "guest starts needing a full");
        CHECK(ss_collect(buf, sizeof buf) == 0, "first collect baselines");
        ss_shutdown();
    }

    printf("stats host: out %u msgs %u B, in %u msgs, conflicts %u, echoes %u, rebinds %u; G1 restored %u\n",
           ssx_stats(H.c)->msgs_out, ssx_stats(H.c)->bytes_out, ssx_stats(H.c)->msgs_in,
           ssx_stats(H.c)->conflicts, ssx_stats(H.c)->echoes, ssx_stats(G2.c)->rebinds,
           ssx_stats(G1.c)->restored);
    ssx_destroy(H.c); ssx_destroy(G1.c); ssx_destroy(G2.c);
    if (g_fail) { printf("%d FAILURES\n", g_fail); return 1; }
    printf("ALL OK\n");
    return 0;
}
