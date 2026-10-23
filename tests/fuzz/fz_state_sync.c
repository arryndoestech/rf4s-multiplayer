/* fz_state_sync - state_sync.c's apply side (every M_DELTA / M_FULL / repair a peer sends): a host and a
 * guest with fake images (the state_sync_test.c table: every rule and addressing mode, pointer-reached
 * blocks, a custom write hook, host-only, SSF_CLAMP0; plus the real game_flags row with its own bits and
 * multi-bit fields, the difficulty word's own-bit pattern, ign_off / ign_mask, width-2/4 rows).
 * Input: [u8 what][u8 knobs][message]. what % 6: host applies it from guest 0 / guest 1, the guest applies
 * it (delta, full or repair), the guest applies it as a full keeping its local changes, the host holds it
 * and applies the held ones (ssx_defer_from_peer / ssx_apply_deferred), or the guest's repair path via a
 * host-made repair first. knobs: pause / disable regions on either side. Then both sides collect and
 * apply one round each way. Checked: bytes next to the synced ones (slot back-pointers, block headers)
 * never change. Seeds: real deltas, fulls and a repair made by the engine itself. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fuzz.h"
#include "state_sync.h"
#include "state_regions.h"

enum { R_FLAGS, R_WALLET, R_BOX, R_CLOCK, R_WEATHER, R_CROPS, R_BOSS, R_GF, R_DIFF, R_RECS, R_HW4, R_MAX2, R_SUM1, R_N };
static const ss_region_t T[] = {
    SSR_PTR("flags", 0x100, 16, 64, SS_BITS, 0, 0),
    SSR_DIRECT("wallet", 0x200, 16, SS_SUM, 4, SSF_CLAMP0),
    SSR_PTR2("box", 0x300, 0x18, 1, 0, 24, 28, 10, 48, SS_HOST_WINS, 0, 0),
    SSR_PTR2("clock", 0x400, 0xB0, 1, 0, 4, 20, 1, 0, SS_MAX_LEX, 4, SSF_CUSTOM),
    SSR_PTR("weather", 0x500, 0x38, 4, SS_HOST_WINS, 0, SSF_HOST_ONLY),
    SSR_PTR2("crops", 0x600, 72, 3, 8, 0, 12, 4, 64, SS_HOST_WINS, 0, 0),
    SSR_DIRECT("boss", 0x700, 8, SS_MAX, 1, 0),
    { "game_flags", 0x800, 1, SS_BITS, 0, 0, 0, 1, 0, 16, 832, 1, 0, 832, 0, 0, k_gameFlagsOwn, k_gameFlagsFields, GAME_FLAGS_FIELDS },
    { "difficulty", 0x900, 0, SS_BITS, 0, 0, 0, 1, 0, 0, 4, 1, 0, 4, 0, 0, k_gsfOwn, NULL, 0 },
    { "recs", 0x910, 0, SS_HOST_WINS, 0, 0, 0, 1, 0, 0, 16, 1, 0, 4, 1, 0xF0, NULL, NULL, 0 },
    SSR_DIRECT("hw4", 0x940, 16, SS_HOST_WINS, 4, 0),
    SSR_DIRECT("max2", 0x960, 8, SS_MAX, 2, 0),
    SSR_DIRECT("sum1", 0x980, 8, SS_SUM, 1, SSF_CLAMP0),
};

typedef struct {
    uint8_t img[0x1000];
    uint8_t flags[16 + 64];
    uint8_t itemdb[0x60];
    uint8_t page[24 + 48 * 10];
    uint8_t task[0xB8];
    uint8_t work[0x50];
    uint8_t weather[0x40];
    uint8_t farm[0x60];
    uint8_t field[3][64 * 4];
    uint8_t gf[16 + 832];
    ss_ctx *c;
} side_t;

static side_t s_h, s_g, s_ref;   /* host, guest; s_ref: a copy of the guest's unsynced bytes */

static void setptr(uint8_t *at, void *p) { memcpy(at, &p, sizeof p); }
static int hook_cb(void *ctx, int region, uint32_t off, void *dst, const void *src, uint32_t len)
{
    (void)ctx;
    if (region == R_CLOCK) {
        if (off > 20 || len > 20 - off) fuzz_fail("clock hook write %u+%u outside the region", off, len);
        memcpy(dst, src, len);
        return 1;
    }
    return 0;
}

static void side_init(side_t *s, int is_host, unsigned v)
{
    int k, f, t;
    if (s->c) ssx_destroy(s->c);
    memset(s, 0, sizeof *s);
    setptr(s->img + 0x100, s->flags);
    setptr(s->img + 0x300, s->itemdb);
    setptr(s->itemdb + 0x18, s->page);
    setptr(s->img + 0x400, s->task);
    setptr(s->task + 0xB0, s->work);
    setptr(s->img + 0x500, s->weather);
    setptr(s->img + 0x600, s->farm);
    for (f = 0; f < 3; f++) setptr(s->farm + 72 + 8 * f, s->field[f]);
    setptr(s->img + 0x800, s->gf);
    for (k = 0; k < 10; k++) { setptr(s->page + 24 + 48 * k + 32, s->page); s->page[24 + 48 * k + 28] = (uint8_t)v; }
    for (k = 0; k < (int)sizeof s->work; k++) s->work[k] = (uint8_t)(v + k);
    for (k = 0; k < 16; k++) s->flags[k] = s->gf[k] = (uint8_t)(0xC0 + k);
    ((int32_t *)(s->img + 0x200))[0] = 1000;
    for (k = 0; k < 64; k++) s->flags[16 + k] = (uint8_t)(v * 7 + k);
    for (k = 0; k < 10; k++) memset(s->page + 24 + 48 * k, (int)(v + k), 28);
    for (k = 0; k < 5; k++) ((uint32_t *)(s->work + 4))[k] = (uint32_t)(k + 1);
    memset(s->weather + 0x38, (int)v, 4);
    for (f = 0; f < 3; f++) for (t = 0; t < 4; t++) memset(s->field[f] + 64 * t, (int)(v + f * 4 + t), 12);
    for (k = 0; k < 832; k++) s->gf[16 + k] = (uint8_t)(k * 13 + v);
    memset(s->img + 0x900, 0x40, 4);
    for (k = 0; k < 16; k++) s->img[0x910 + k] = (uint8_t)(k + v);
    s->c = ssx_create(is_host, s->img, T, R_N, NULL, NULL);
    ssx_set_write_hook(s->c, hook_cb, s);
}

/* the unsynced neighbours of the guest's synced bytes */
static int same_unsynced(const side_t *a, const side_t *b)
{
    int k, f, t;
    if (memcmp(a->flags, b->flags, 16) || memcmp(a->gf, b->gf, 16) || memcmp(a->itemdb, b->itemdb, sizeof a->itemdb)) return 0;
    if (memcmp(a->page, b->page, 24)) return 0;
    for (k = 0; k < 10; k++) if (memcmp(a->page + 24 + 48 * k + 28, b->page + 24 + 48 * k + 28, 20)) return 0;
    if (memcmp(a->task, b->task, sizeof a->task) || memcmp(a->work, b->work, 4) || memcmp(a->work + 24, b->work + 24, sizeof a->work - 24)) return 0;
    if (memcmp(a->weather, b->weather, 0x38) || memcmp(a->farm, b->farm, sizeof a->farm)) return 0;
    for (f = 0; f < 3; f++) for (t = 0; t < 4; t++) if (memcmp(a->field[f] + 64 * t + 12, b->field[f] + 64 * t + 12, 52)) return 0;
    if (memcmp(a->img, b->img, 0x100) || memcmp(a->img + 0x210, b->img + 0x210, 0xF0) || memcmp(a->img + 0x990, b->img + 0x990, 0x1000 - 0x990)) return 0;
    return 1;
}

static uint8_t s_buf[1 << 16];

/* both sides fresh: the guest has the host's full and a local change of its own; the host one too */
static void setup(void)
{
    int n;
    side_init(&s_h, 1, 3);
    side_init(&s_g, 0, 9);
    ssx_peer_join(s_h.c, 0);
    ssx_peer_join(s_h.c, 1);
    n = ssx_full_snapshot_for_peer(s_h.c, 0, s_buf, sizeof s_buf);
    if (n <= 0 || ssx_apply_from_peer(s_g.c, 0, s_buf, n)) fuzz_fail("setup: full snapshot");
    ssx_full_snapshot_for_peer(s_h.c, 1, s_buf, sizeof s_buf);
    ((int32_t *)(s_g.img + 0x200))[1] += 5;
    s_g.flags[20] ^= 0x11;
    s_g.gf[16 + 100] ^= 0xFF;
    ((uint32_t *)(s_h.work + 4))[0] += 1;
    s_h.img[0x941] ^= 1;
}

static void put_seed(int what, int knobs, const uint8_t *m, int n)
{
    static uint8_t b[1 << 16];
    if (n <= 0 || n + 2 > (int)sizeof b) return;
    b[0] = (uint8_t)what; b[1] = (uint8_t)knobs;
    memcpy(b + 2, m, (size_t)n);
    fuzz_seed(b, (size_t)n + 2);
}

const char *fuzz_name(void) { return "state_sync"; }

void fuzz_init(void)
{
    int n;
    uint32_t ranges[6] = { R_FLAGS, 0, 64, R_GF, 0, 832 };
    setup();
    n = ssx_collect_for_peer(s_g.c, 0, s_buf, sizeof s_buf);      put_seed(0, 0, s_buf, n);   /* guest delta -> host */
    put_seed(4, 0, s_buf, n);
    n = ssx_collect_for_peer(s_h.c, 0, s_buf, sizeof s_buf);      put_seed(2, 0, s_buf, n);   /* host delta -> guest */
    n = ssx_full_snapshot_for_peer(s_h.c, 0, s_buf, sizeof s_buf); put_seed(2, 0, s_buf, n);  /* full -> guest */
    put_seed(3, 0, s_buf, n);
    n = ssx_repair_for_peer(s_h.c, 0, ranges, 2, s_buf, sizeof s_buf); put_seed(2, 0, s_buf, n);   /* repair */
    setup();
    s_g.gf[16 + 300] ^= 0x3C;
    ((uint32_t *)(s_g.img + 0x960))[0] = 0xFFFFFFFF;
    s_g.img[0x980] = 200;
    n = ssx_collect_for_peer(s_g.c, 0, s_buf, sizeof s_buf);      put_seed(1, 0x21, s_buf, n);
    fuzz_set_max(8192);
}

void fuzz_one(const uint8_t *data, size_t len)
{
    const uint8_t *msg;
    int n, what, knobs, k;
    if (len < 2) return;
    what = data[0] % 6;
    knobs = data[1];
    msg = data + 2;
    n = (int)len - 2;
    setup();
    if (knobs & 0x01) ssx_set_region_paused(s_g.c, R_FLAGS, 1);
    if (knobs & 0x02) ssx_set_region_paused(s_g.c, R_GF, 1);
    if (knobs & 0x04) ssx_set_region_enabled(s_g.c, R_BOX, 0);
    if (knobs & 0x08) ssx_set_region_paused(s_h.c, R_WALLET, 1);
    if (knobs & 0x10) ssx_set_region_enabled(s_h.c, R_GF, 0);
    if (knobs & 0x20) ssx_peer_leave(s_h.c, 1);
    s_ref = s_g;
    switch (what) {
    case 0: ssx_apply_from_peer(s_h.c, 0, msg, n); break;
    case 1: ssx_apply_from_peer(s_h.c, (knobs >> 6) & 3, msg, n); break;
    case 2: ssx_apply_from_peer(s_g.c, 0, msg, n); break;
    case 3: ssx_apply_full_keep_local(s_g.c, msg, n); break;
    case 4: ssx_defer_from_peer(s_h.c, 0, msg, n); ssx_defer_from_peer(s_h.c, 1, msg, n); ssx_apply_deferred(s_h.c); break;
    case 5: ssx_apply_from_peer(s_g.c, (knobs >> 6) & 3, msg, n); ssx_apply_from_peer(s_h.c, 2, msg, n); break;
    }
    if (!same_unsynced(&s_g, &s_ref)) fuzz_fail("the guest's unsynced bytes changed");
    /* one round each way afterwards */
    n = ssx_collect_for_peer(s_g.c, 0, s_buf, sizeof s_buf);
    if (n > 0 && ssx_apply_from_peer(s_h.c, 0, s_buf, n)) fuzz_fail("the host refused the guest's own collect");
    n = ssx_collect_for_peer(s_h.c, 0, s_buf, sizeof s_buf);
    if (n > 0 && ssx_apply_from_peer(s_g.c, 0, s_buf, n)) fuzz_fail("the guest refused the host's own collect");
    for (k = 0; k < R_N; k++) {
        ssx_snap_hash(s_h.c, 0, k, 0, ssx_region_bytes(s_h.c, k), 7);
        ssx_snap_hash(s_g.c, 0, k, 0, ssx_region_bytes(s_g.c, k), 7);
        ssx_region_comparable(s_h.c, 0, k, ssx_msgs_applied(s_g.c));
    }
}
