/* state_sync engine test: one host and two guests, each with its own fake module image and
 * heap blocks reached through pointers (like RF4S's globals). Build + run:
 *   cmd //c "C:\abs\path\tests\build_state_sync_test.bat" */
#include "state_sync.h"
#include "state_regions.h"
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

    /* 5b. overspending clamps at 0 on the host and converges */
    gold(&H)[2] -= 40;
    gold(&G1)[2] -= 40;      /* 60 - 80 < 0 */
    pump();
    CHECK(gold(&H)[2] == 0 && gold(&G1)[2] == 0 && gold(&G2)[2] == 0,
          "clamp %d %d %d", gold(&H)[2], gold(&G1)[2], gold(&G2)[2]);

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
