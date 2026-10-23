/* Shared-world state replication engine. See state_sync.h for the model and wire format. */
#include "state_sync.h"
#include "state_regions.h"
#include <stdlib.h>
#include <string.h>

#define SS_GAP_BYTES 8   /* coalesce runs separated by at most this many unchanged bytes */

typedef struct {
    uint32_t lsize;        /* logical bytes */
    uint32_t block_bytes;  /* count * size */
    uint32_t unit;         /* alignment unit of runs */
    uint8_t *live;         /* gathered live bytes */
    uint8_t *present;      /* per block */
    uintptr_t *lastptr;    /* per block */
    int disabled;          /* not synced right now (ss_set_region_enabled) */
    int paused;            /* ss_set_region_paused: this PC neither sends nor restores it; a guest still
                              records the host's values (snap) and gets them back when it ends */
    uint8_t *snap[SS_MAX_PEERS];
    uint32_t *deficit;     /* SS_SUM + SSF_CLAMP0, per element: how far the shared value is below 0
                              (memory shows 0; live holds the true, possibly negative value) */
    uint32_t stamp;
    uint32_t t_out, t_in, t_conf;   /* traffic: runs sent, runs applied, host conflicts */
    int16_t *fmap;         /* region with fields: per logical bit, the field index or -1 */
    /* desync checks (syncguard): ver[p] changes with every write to snap[p] (desync.c caches its hashes
     * by it); oseq[p] (host) = number of the last message to guest p that carried this region, or of the
     * next one after a crossing guest message (its echo) */
    uint32_t ver[SS_MAX_PEERS];
    uint32_t oseq[SS_MAX_PEERS];
} ss_rstate;

/* a guest message the host holds for later (ssx_defer_from_peer) */
typedef struct ss_held {
    struct ss_held *next;
    int peer, len;
    uint8_t msg[1];
} ss_held;
#define SS_HELD_CAP (8u << 20)   /* bytes held at most (a night's deltas are a few KB) */

struct ss_ctx {
    int is_host;
    uint8_t *img;
    const ss_region_t *tab;
    int n;
    ss_ready_fn ready;
    void *ready_ctx;
    ss_write_fn write;
    void *write_ctx;
    ss_rstate *rs;
    int npeers;                     /* snapshots allocated */
    uint8_t peer_on[SS_MAX_PEERS];
    uint8_t valid[SS_MAX_PEERS];
    uint32_t sent[SS_MAX_PEERS];    /* host: messages produced for that guest */
    uint32_t recv;                  /* guest: host messages applied */
    uint32_t stamp;
    int need_full;
    ss_stats st;
    ss_held *held, **heldTail;      /* host: deferred guest messages, arrival order */
    uint32_t heldBytes;
};

/* ------------------------------------------------------------------ helpers */

static uint32_t rd_le(const uint8_t *p, int w)
{
    uint32_t v = 0;
    int i;
    for (i = w - 1; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}

static void wr_le(uint8_t *p, int w, uint32_t v)
{
    int i;
    for (i = 0; i < w; i++) { p[i] = (uint8_t)v; v >>= 8; }
}

static int put_varint(uint8_t *out, int cap, int pos, uint32_t v)
{
    do {
        if (pos >= cap) return -1;
        out[pos++] = (uint8_t)((v & 0x7F) | (v > 0x7F ? 0x80 : 0));
        v >>= 7;
    } while (v);
    return pos;
}

static int get_varint(const uint8_t *in, int len, int pos, uint32_t *v)
{
    uint32_t r = 0;
    int shift = 0;
    for (;;) {
        uint8_t b;
        if (pos >= len || shift > 28) return -1;
        b = in[pos++];
        r |= (uint32_t)(b & 0x7F) << shift;
        if (!(b & 0x80)) break;
        shift += 7;
    }
    *v = r;
    return pos;
}

/* This PC's own bits of logical byte k (never sent, never overwritten); 0 = none. */
static uint8_t ign_bits(const ss_region_t *r, uint32_t k)
{
    if (!r->ign_period) return 0;
    if (r->ign_pat) return r->ign_pat[k % r->ign_period];
    return (k % r->ign_period == r->ign_off) ? r->ign_mask : 0;
}

static int has_ign(const ss_region_t *r) { return r->ign_period && (r->ign_pat || r->ign_mask); }

/* ---- multi-bit fields of an SS_BITS region (ss_field_t; the game flags' REG_ numbers) ----
 * Bit n of the region = byte n >> 3, bit n & 7; a field's first bit is its most significant
 * (PackedFlags_ReadField_MSBFirst +0x241210). `p` points at logical byte `base`. */
static uint32_t fld_get(const uint8_t *p, uint32_t base, const ss_field_t *f)
{
    uint32_t v = 0, n;
    for (n = f->bit; n < (uint32_t)f->bit + f->width; n++) v = (v << 1) | ((p[(n >> 3) - base] >> (n & 7)) & 1u);
    return v;
}

static void fld_put(uint8_t *p, uint32_t base, const ss_field_t *f, uint32_t v)
{
    uint32_t n, i = 0;
    for (n = f->bit; n < (uint32_t)f->bit + f->width; n++, i++) {
        uint8_t m = (uint8_t)(1u << (n & 7));
        if ((v >> (f->width - 1 - i)) & 1u) p[(n >> 3) - base] |= m; else p[(n >> 3) - base] &= (uint8_t)~m;
    }
}

static uint32_t fld_max(const ss_field_t *f) { return f->width >= 32 ? 0xFFFFFFFFu : (1u << f->width) - 1; }

static uint32_t fld_add(const ss_field_t *f, uint32_t v, int64_t d)
{
    int64_t x = (int64_t)v + d;
    return x < 0 ? 0 : x > (int64_t)fld_max(f) ? fld_max(f) : (uint32_t)x;
}

/* first and one-past-last byte of a field */
static uint32_t fld_lo(const ss_field_t *f) { return (uint32_t)f->bit >> 3; }
static uint32_t fld_hi(const ss_field_t *f) { return (((uint32_t)f->bit + f->width - 1) >> 3) + 1; }

/* the bits of byte a that belong to a field lying wholly inside bytes [off, off + n) */
static uint8_t fld_bits_in(const ss_region_t *r, const ss_rstate *s, uint32_t a, uint32_t off, uint32_t n)
{
    uint8_t m = 0;
    int j;
    for (j = 0; j < 8; j++) {
        int fi = s->fmap[a * 8 + (uint32_t)j];
        if (fi >= 0 && fld_lo(&r->fields[fi]) >= off && fld_hi(&r->fields[fi]) <= off + n) m |= (uint8_t)(1u << j);
    }
    return m;
}

/* grow [*start, *end) until no field crosses either end */
static void fld_extend(const ss_region_t *r, const ss_rstate *s, uint32_t *start, uint32_t *end)
{
    for (;;) {
        uint32_t lo = *start, hi = *end;
        int j;
        for (j = 0; j < 8; j++) {
            int a = s->fmap[*start * 8 + (uint32_t)j], b = s->fmap[(*end - 1) * 8 + (uint32_t)j];
            if (a >= 0 && fld_lo(&r->fields[a]) < lo) lo = fld_lo(&r->fields[a]);
            if (b >= 0 && fld_hi(&r->fields[b]) > hi) hi = fld_hi(&r->fields[b]);
        }
        if (lo == *start && hi == *end) return;
        *start = lo;
        *end = hi;
    }
}

static uint8_t *block_ptr(const ss_ctx *c, const ss_region_t *r, uint32_t b)
{
    uint8_t *p = c->img + r->base_rva;
    if (r->deref == 0) return p;
    p = *(uint8_t *const *)p;
    if (!p) return NULL;
    if (r->deref == 1) return p;
    return *(uint8_t *const *)(p + r->ptr_off + (size_t)b * r->ptr_stride);
}

/* ---- SS_SUM + SSF_CLAMP0: overdraft instead of a lossy clamp ----
 * Two players spending the same purse inside one sync window can take the sum below 0. The true
 * value (live, snapshots, wire) then goes negative and stays exact on every PC; the game's memory
 * shows 0 and the element's deficit holds the difference. Whatever this PC's game adds while a
 * deficit is open pays it first (overdraft_gather), so the overspend is taken back from the next
 * earnings instead of being lost (the old host-only clamp kept both purchases for the price of one),
 * and a guest's memory never wraps to ~4.29e9 when the host's spending crosses its own. */
static uint32_t width_mask(int w) { return w == 4 ? 0xFFFFFFFFu : ((1u << (8 * w)) - 1); }
static int      width_neg(uint32_t v, int w) { return (v >> (8 * w - 1)) & 1; }

static uint8_t *elem_mem(const ss_region_t *r, uint8_t *bp, uint32_t in)
{
    return bp + r->offset + (size_t)(in / r->size) * r->stride + in % r->size;
}

/* gather, block b just copied to dst: an open deficit takes what the game added here, then dst
 * becomes the true value (memory - deficit) */
static void overdraft_gather(ss_ctx *c, int i, uint32_t b, uint8_t *bp, uint8_t *dst)
{
    const ss_region_t *r = &c->tab[i];
    ss_rstate *s = &c->rs[i];
    int w = r->width;
    uint32_t in, mask = width_mask(w);
    for (in = 0; in < s->block_bytes; in += (uint32_t)w) {
        uint32_t idx = (b * s->block_bytes + in) / (uint32_t)w, d = s->deficit[idx], m;
        if (!d) continue;
        m = rd_le(dst + in, w);
        if (m) {
            uint32_t pay = m < d ? m : d;
            m -= pay;
            d -= pay;
            s->deficit[idx] = d;
            wr_le(elem_mem(r, bp, in), w, m);
        }
        wr_le(dst + in, w, (m - d) & mask);
    }
}

/* put_live for an overdraft region: memory = max(0, true value), the rest is the deficit */
static void overdraft_put(ss_ctx *c, int i, uint32_t off, uint32_t len)
{
    const ss_region_t *r = &c->tab[i];
    ss_rstate *s = &c->rs[i];
    uint32_t w = r->width, a, end = off + len, mask = width_mask((int)w);
    for (a = off - off % w; a < end; a += w) {
        uint32_t b = a / s->block_bytes, v = rd_le(s->live + a, (int)w);
        uint8_t *bp;
        int neg = width_neg(v, (int)w);
        if (!s->present[b] || !(bp = block_ptr(c, r, b))) continue;
        s->deficit[a / w] = neg ? (0u - v) & mask : 0;
        wr_le(elem_mem(r, bp, a % s->block_bytes), (int)w, neg ? 0 : v);
    }
}

/* Read the region's live bytes into rs->live; track block presence and pointer changes. */
static void gather(ss_ctx *c, int i)
{
    const ss_region_t *r = &c->tab[i];
    ss_rstate *s = &c->rs[i];
    uint32_t b, e;
    for (b = 0; b < r->ptr_count; b++) {
        uint8_t *bp = block_ptr(c, r, b);
        uint8_t *dst = s->live + (size_t)b * s->block_bytes;
        s->present[b] = bp != NULL;
        if (bp) {
            if (r->count == 1 || r->stride == r->size)
                memcpy(dst, bp + r->offset, s->block_bytes);
            else
                for (e = 0; e < r->count; e++)
                    memcpy(dst + (size_t)e * r->size, bp + r->offset + (size_t)e * r->stride, r->size);
            if (has_ign(r)) {   /* local-only bits read as 0: never a change */
                uint32_t k, base = b * s->block_bytes;
                for (k = 0; k < s->block_bytes; k++) dst[k] &= (uint8_t)~ign_bits(r, base + k);
            }
        }
        if (bp && s->deficit) overdraft_gather(c, i, b, bp, dst);
        if ((uintptr_t)bp != s->lastptr[b]) {
            if (bp && s->lastptr[b]) c->st.rebinds++;
            if (bp && !c->is_host && c->valid[0]) {
                /* a re-created object: take it as the baseline and ask for the host's copy */
                memcpy(s->snap[0] + (size_t)b * s->block_bytes, dst, s->block_bytes);
                s->ver[0]++;
                c->need_full = 1;
            }
            /* host: keep the snapshots, the new content goes out as changes */
            s->lastptr[b] = (uintptr_t)bp;
        }
    }
    s->stamp = c->stamp;
}

/* Write logical bytes [off, off+len) of rs->live back to memory. */
static void put_live(ss_ctx *c, int i, uint32_t off, uint32_t len)
{
    const ss_region_t *r = &c->tab[i];
    ss_rstate *s = &c->rs[i];
    if (s->deficit) { overdraft_put(c, i, off, len); return; }
    while (len) {
        uint32_t b = off / s->block_bytes, in = off % s->block_bytes;
        uint32_t e = in / r->size, eo = in % r->size;
        uint32_t n = r->size - eo;
        if (n > len) n = len;
        if (s->present[b]) {
            uint8_t *bp = block_ptr(c, r, b);
            if (bp) {
                uint8_t *dst = bp + r->offset + (size_t)e * r->stride + eo;
                if (has_ign(r)) {   /* keep this PC's own bits */
                    uint32_t k;
                    for (k = 0; k < n; k++) {
                        uint8_t m = ign_bits(r, off + k);
                        dst[k] = (uint8_t)((s->live[off + k] & ~m) | (dst[k] & m));
                    }
                } else if (!((r->flags & SSF_CUSTOM) && c->write &&
                      c->write(c->write_ctx, i, off, dst, s->live + off, n)))
                    memcpy(dst, s->live + off, n);
            }
        }
        off += n;
        len -= n;
    }
}

static int unit_present(const ss_rstate *s, uint32_t off)
{
    return s->present[off / s->block_bytes];
}

static int lex_greater(const uint8_t *a, const uint8_t *b, uint32_t size)
{
    int k;
    for (k = (int)(size / 4) - 1; k >= 0; k--) {
        uint32_t x = rd_le(a + 4 * k, 4), y = rd_le(b + 4 * k, 4);
        if (x != y) return x > y;
    }
    return 0;
}

static int world_ready(ss_ctx *c)
{
    return !c->ready || c->ready(c->ready_ctx);
}

/* ------------------------------------------------------------------ lifecycle */

static void drop_deferred(ss_ctx *c, int peer);   /* peer -1: all */

/* fields: SS_BITS, one block of one element, sorted, inside the region, no overlap, no own bit */
static int fields_valid(const ss_region_t *r)
{
    uint32_t k, end = 0, n, bits = r->size * 8;
    if (!r->nfields) return 1;
    if (!r->fields || r->rule != SS_BITS || r->ptr_count != 1 || r->count != 1) return 0;
    for (k = 0; k < r->nfields; k++) {
        const ss_field_t *f = &r->fields[k];
        if (f->width < 2 || f->width > 32 || f->rule > SS_FIELD_SUM || f->bit < end || (uint32_t)f->bit + f->width > bits) return 0;
        end = (uint32_t)f->bit + f->width;
        for (n = f->bit; n < end; n++) if ((ign_bits(r, n >> 3) >> (n & 7)) & 1u) return 0;
    }
    return 1;
}

ss_ctx *ssx_create(int is_host, uint8_t *image_base, const ss_region_t *table, int count,
                   ss_ready_fn ready, void *ready_ctx)
{
    ss_ctx *c;
    int i, p;
    if (!image_base || !table || count <= 0 || count > 0xFFFF) return NULL;
    for (i = 0; i < count; i++) {
        const ss_region_t *r = &table[i];
        uint32_t w = r->width ? r->width : 1;
        if (!r->size || !r->ptr_count || !r->count || r->deref > 2) return NULL;
        if (r->deref < 2 && r->ptr_count != 1) return NULL;
        if (r->count > 1 && r->stride < r->size) return NULL;
        if ((r->rule == SS_SUM || r->rule == SS_MAX) && (!(w == 1 || w == 2 || w == 4) || r->size % w))
            return NULL;
        if (r->rule == SS_HOST_WINS && (!(w == 1 || w == 2 || w == 4) || r->size % w)) return NULL;
        if (r->rule == SS_MAX_LEX && r->size % 4) return NULL;
        if (r->rule > SS_MAX_LEX) return NULL;
        if (r->ign_pat && !r->ign_period) return NULL;
        if (!fields_valid(r)) return NULL;
        if ((r->flags & SSF_ITEMS) && (r->size % SS_ITEM_BYTES || (r->flags & SSF_CSTR))) return NULL;
    }
    c = (ss_ctx *)calloc(1, sizeof *c);
    if (!c) return NULL;
    c->is_host = is_host;
    c->img = image_base;
    c->tab = table;
    c->n = count;
    c->ready = ready;
    c->ready_ctx = ready_ctx;
    c->npeers = is_host ? SS_MAX_PEERS : 1;
    c->rs = (ss_rstate *)calloc((size_t)count, sizeof *c->rs);
    if (!c->rs) { free(c); return NULL; }
    for (i = 0; i < count; i++) {
        const ss_region_t *r = &table[i];
        ss_rstate *s = &c->rs[i];
        s->block_bytes = r->count * r->size;
        s->lsize = r->ptr_count * s->block_bytes;
        s->unit = r->rule == SS_MAX_LEX ? r->size
                : (r->rule == SS_SUM || r->rule == SS_MAX) ? r->width
                : (r->rule == SS_HOST_WINS && r->width > 1) ? r->width : 1;
        s->live = (uint8_t *)calloc(s->lsize, 1);
        s->present = (uint8_t *)calloc(r->ptr_count, 1);
        s->lastptr = (uintptr_t *)calloc(r->ptr_count, sizeof(uintptr_t));
        if (!s->live || !s->present || !s->lastptr) { ssx_destroy(c); return NULL; }
        if (r->rule == SS_SUM && (r->flags & SSF_CLAMP0)
            && !(s->deficit = (uint32_t *)calloc(s->lsize / r->width, sizeof(uint32_t)))) { ssx_destroy(c); return NULL; }
        if (r->nfields) {
            uint32_t k, n;
            if (!(s->fmap = (int16_t *)malloc((size_t)s->lsize * 8 * sizeof(int16_t)))) { ssx_destroy(c); return NULL; }
            for (n = 0; n < s->lsize * 8; n++) s->fmap[n] = -1;
            for (k = 0; k < r->nfields; k++)
                for (n = r->fields[k].bit; n < (uint32_t)r->fields[k].bit + r->fields[k].width; n++) s->fmap[n] = (int16_t)k;
        }
        for (p = 0; p < c->npeers; p++) {
            s->snap[p] = (uint8_t *)calloc(s->lsize, 1);
            if (!s->snap[p]) { ssx_destroy(c); return NULL; }
        }
    }
    if (!is_host) { c->peer_on[0] = 1; c->need_full = 1; }
    c->heldTail = &c->held;
    return c;
}

void ssx_destroy(ss_ctx *c)
{
    int i, p;
    if (!c) return;
    if (c->rs) {
        for (i = 0; i < c->n; i++) {
            free(c->rs[i].live);
            free(c->rs[i].present);
            free(c->rs[i].lastptr);
            free(c->rs[i].deficit);
            free(c->rs[i].fmap);
            for (p = 0; p < SS_MAX_PEERS; p++) free(c->rs[i].snap[p]);
        }
        free(c->rs);
    }
    if (c->heldTail) drop_deferred(c, -1);
    free(c);
}

void ssx_set_write_hook(ss_ctx *c, ss_write_fn fn, void *ctx) { c->write = fn; c->write_ctx = ctx; }

void ssx_reset(ss_ctx *c)
{
    int i;
    memset(c->valid, 0, sizeof c->valid);
    for (i = 0; i < c->n; i++) {
        int p;
        for (p = 0; p < SS_MAX_PEERS; p++) c->rs[i].ver[p]++;
        memset(c->rs[i].lastptr, 0, c->tab[i].ptr_count * sizeof(uintptr_t));
        memset(c->rs[i].present, 0, c->tab[i].ptr_count);
        if (c->rs[i].deficit) memset(c->rs[i].deficit, 0, c->rs[i].lsize / c->tab[i].width * sizeof(uint32_t));
    }
    if (!c->is_host) c->need_full = 1;
    drop_deferred(c, -1);
}

void ssx_peer_join(ss_ctx *c, int peer)
{
    if (!c->is_host || peer < 0 || peer >= SS_MAX_PEERS) return;
    c->peer_on[peer] = 1;
    c->valid[peer] = 0;
    drop_deferred(c, peer);   /* held against the snapshot that is replaced now */
    /* sent[peer] keeps counting: the next full snapshot carries it, so the guest's acks (and any of
     * its messages that crossed the full) are numbered against this counter, also after a rejoin */
}

void ssx_peer_leave(ss_ctx *c, int peer)
{
    if (!c->is_host || peer < 0 || peer >= SS_MAX_PEERS) return;
    c->peer_on[peer] = 0;
    c->valid[peer] = 0;
    drop_deferred(c, peer);
}

int ssx_peer_needs_full(ss_ctx *c, int peer)
{
    if (peer < 0 || peer >= c->npeers) return 0;
    return c->peer_on[peer] && !c->valid[peer];
}

int ssx_need_full(ss_ctx *c) { return c->need_full; }
const ss_stats *ssx_stats(ss_ctx *c) { return &c->st; }
int ssx_region_count(ss_ctx *c) { return c->n; }
uint32_t ssx_region_bytes(ss_ctx *c, int region)
{
    return (region >= 0 && region < c->n) ? c->rs[region].lsize : 0;
}

void ssx_rebaseline(ss_ctx *c)
{
    int i, p;
    if (!world_ready(c)) return;
    c->stamp++;
    for (i = 0; i < c->n; i++) {
        ss_rstate *s = &c->rs[i];
        gather(c, i);
        for (p = 0; p < c->npeers; p++)
            if (c->peer_on[p]) { memcpy(s->snap[p], s->live, s->lsize); s->ver[p]++; }
    }
    for (p = 0; p < c->npeers; p++)
        if (c->peer_on[p]) c->valid[p] = 1;
}

/* ------------------------------------------------------------------ collect */

static int put_hdr(uint8_t *out, int cap, int kind, uint32_t ack)
{
    if (cap < SS_HDR_BYTES) return -1;
    out[0] = SS_WIRE_VERSION;
    out[1] = (uint8_t)kind;
    wr_le(out + 2, 4, ack);
    return SS_HDR_BYTES;
}

/* Emit the changed runs of region i for peer p. Returns the new position, or -(pos)-1 when
 * the buffer filled up (runs that did not fit stay unsynced for the next collect). */
static int emit_delta(ss_ctx *c, int i, int p, uint8_t *out, int cap, int pos)
{
    const ss_region_t *r = &c->tab[i];
    ss_rstate *s = &c->rs[i];
    uint8_t *snap = s->snap[p];
    uint32_t u = s->unit, off = 0;
    /* host->guest host_wins runs are never gap-coalesced: gap bytes would overwrite a
     * guest's pending local change that the host never touched */
    int coalesce = !(c->is_host && r->rule == SS_HOST_WINS);
    uint32_t gap_units = coalesce ? (SS_GAP_BYTES + u - 1) / u : 0;
    while (off < s->lsize) {
        uint32_t start, end, k, len;
        int hp, pl;
        if (!unit_present(s, off) || !memcmp(s->live + off, snap + off, u)) { off += u; continue; }
        start = off;
        end = off + u;
        for (;;) {
            uint32_t probe = end, gaps = 0, found = 0;
            while (probe < s->lsize && gaps <= gap_units) {
                if (!unit_present(s, probe)) break;
                if (memcmp(s->live + probe, snap + probe, u)) { found = 1; break; }
                probe += u;
                gaps++;
            }
            if (!found || gaps > gap_units) break;
            end = probe + u;
        }
        if (s->fmap) fld_extend(r, s, &start, &end);   /* every field it touches, whole: old and new value travel */
        len = end - start;
        {   /* split a run that does not fit; the rest goes in the next message */
            int avail = cap - pos - 12, mul = r->rule == SS_BITS ? 2 : 1;
            uint32_t maxlen = avail > 0 ? (uint32_t)(avail / mul) / u * u : 0;
            if (maxlen < u) return -pos - 1;
            if (len > maxlen) {
                len = maxlen;
                end = start + len;
                /* never through a field: end before the field that crosses the cut */
                while (s->fmap && end < s->lsize && s->fmap[end * 8 - 1] >= 0 && s->fmap[end * 8 - 1] == s->fmap[end * 8])
                    end = fld_lo(&r->fields[s->fmap[end * 8]]);
                if (end <= start) return -pos - 1;
                len = end - start;
            }
        }
        pl = (int)len * (r->rule == SS_BITS ? 2 : 1);
        /* header */
        if (pos + 2 > cap) return -pos - 1;
        hp = pos;
        out[hp] = (uint8_t)i;
        out[hp + 1] = (uint8_t)(i >> 8);
        pos += 2;
        pos = put_varint(out, cap, pos, start);
        if (pos >= 0) pos = put_varint(out, cap, pos, len);
        if (pos < 0 || pos + pl > cap) return -hp - 1;
        if (r->rule == SS_BITS) {
            for (k = 0; k < len; k++) out[pos + k] = (uint8_t)(s->live[start + k] ^ snap[start + k]);
            memcpy(out + pos + len, s->live + start, len);
        } else if (r->rule == SS_SUM) {
            for (k = 0; k < len; k += u) {
                uint32_t d = rd_le(s->live + start + k, (int)u) - rd_le(snap + start + k, (int)u);
                wr_le(out + pos + k, (int)u, d);
            }
        } else {
            memcpy(out + pos, s->live + start, len);
        }
        pos += pl;
        memcpy(snap + start, s->live + start, len);
        s->ver[p]++;
        s->oseq[p] = c->sent[p] + 1;   /* this message's number (collect counts it when it is not empty) */
        c->st.runs_out++;
        s->t_out++;
        off = end;
    }
    return pos;
}

int ssx_collect_for_peer(ss_ctx *c, int peer, uint8_t *out, int cap)
{
    int i, pos;
    if (peer < 0 || peer >= c->npeers || !c->peer_on[peer] || !out) return -1;
    if (!world_ready(c)) return 0;
    if (c->is_host && !c->valid[peer]) return 0;       /* waiting for its full snapshot */
    pos = put_hdr(out, cap, 0, c->is_host ? 0 : c->recv);
    if (pos < 0) return -1;
    c->stamp++;
    for (i = 0; i < c->n; i++) {
        const ss_region_t *r = &c->tab[i];
        ss_rstate *s = &c->rs[i];
        if (s->disabled || s->paused) continue;
        gather(c, i);
        if (!c->valid[peer]) continue;                  /* guest before any baseline */
        if (!c->is_host && (r->flags & SSF_HOST_ONLY)) {
            /* host-only: force local drift back to the host's value */
            uint32_t off;
            for (off = 0; off < s->lsize; off++)
                if (unit_present(s, off) && s->live[off] != s->snap[0][off]) {
                    uint32_t a = off;
                    while (off < s->lsize && unit_present(s, off) && s->live[off] != s->snap[0][off]) off++;
                    memcpy(s->live + a, s->snap[0] + a, off - a);
                    put_live(c, i, a, off - a);
                    c->st.restored += off - a;
                }
            continue;
        }
        pos = emit_delta(c, i, peer, out, cap, pos);
        if (pos < 0) { pos = -pos - 1; break; }
    }
    if (!c->valid[peer]) {
        /* guest's first collect: baseline its own memory */
        for (i = 0; i < c->n; i++) { memcpy(c->rs[i].snap[peer], c->rs[i].live, c->rs[i].lsize); c->rs[i].ver[peer]++; }
        c->valid[peer] = 1;
        return 0;
    }
    if (pos == SS_HDR_BYTES) return 0;
    if (c->is_host) c->sent[peer]++;
    c->st.msgs_out++;
    c->st.bytes_out += (uint32_t)pos;
    return pos;
}

int ssx_full_size(ss_ctx *c)
{
    int i;
    int64_t total = SS_HDR_BYTES;
    for (i = 0; i < c->n; i++)
        total += (int64_t)c->tab[i].ptr_count * (2 + 5 + 5) + c->rs[i].lsize;
    return total > 0x7FFFFFFF ? 0x7FFFFFFF : (int)total;
}

int ssx_full_snapshot_for_peer(ss_ctx *c, int peer, uint8_t *out, int cap)
{
    int i, pos;
    if (!c->is_host || peer < 0 || peer >= SS_MAX_PEERS || !c->peer_on[peer] || !out) return -1;
    if (!world_ready(c)) return 0;
    if (cap < ssx_full_size(c)) return -ssx_full_size(c);
    /* ack field = this guest's message count including this full: the guest numbers its acks from it */
    pos = put_hdr(out, cap, 1, c->sent[peer] + 1);
    c->stamp++;
    for (i = 0; i < c->n; i++) {
        ss_rstate *s = &c->rs[i];
        uint32_t b = 0, nb = c->tab[i].ptr_count;
        /* a paused region is sent too: a full is absolute, and a guest without it would restore a
         * host-only region (weather) to a baseline it never received */
        if (s->disabled) continue;
        gather(c, i);
        while (b < nb) {
            uint32_t b0, start, len;
            if (!s->present[b]) { b++; continue; }
            b0 = b;
            while (b < nb && s->present[b]) b++;
            start = b0 * s->block_bytes;
            len = (b - b0) * s->block_bytes;
            out[pos] = (uint8_t)i;
            out[pos + 1] = (uint8_t)(i >> 8);
            pos = put_varint(out, cap, pos + 2, start);
            pos = put_varint(out, cap, pos, len);
            memcpy(out + pos, s->live + start, len);
            memcpy(s->snap[peer] + start, s->live + start, len);
            s->ver[peer]++;
            s->oseq[peer] = c->sent[peer] + 1;
            pos += (int)len;
            c->st.runs_out++;
        }
    }
    c->valid[peer] = 1;
    c->sent[peer]++;
    c->st.msgs_out++;
    c->st.bytes_out += (uint32_t)pos;
    return pos;
}

/* ------------------------------------------------------------------ apply */

/* Validate the whole message first so a malformed one never half-applies. */
static int validate(ss_ctx *c, const uint8_t *msg, int len, int *kind, uint32_t *ack)
{
    int pos = SS_HDR_BYTES;
    if (!msg || len < SS_HDR_BYTES || msg[0] != SS_WIRE_VERSION || msg[1] > 2) return -1;
    *kind = msg[1];
    *ack = rd_le(msg + 2, 4);
    while (pos < len) {
        uint32_t reg, off, n, pl;
        const ss_rstate *s;
        if (pos + 2 > len) return -1;
        reg = (uint32_t)msg[pos] | ((uint32_t)msg[pos + 1] << 8);
        pos = get_varint(msg, len, pos + 2, &off);
        if (pos < 0) return -1;
        pos = get_varint(msg, len, pos, &n);
        if (pos < 0 || reg >= (uint32_t)c->n || !n) return -1;
        s = &c->rs[reg];
        if (off > s->lsize || n > s->lsize - off || off % s->unit || n % s->unit) return -1;
        pl = (*kind == 0 && c->tab[reg].rule == SS_BITS) ? 2 * n : n;
        if (pl > (uint32_t)(len - pos)) return -1;
        pos += (int)pl;
    }
    return 0;
}

static void apply_run(ss_ctx *c, int peer, int i, uint32_t off, uint32_t n,
                      const uint8_t *pl, int full, int crossing)
{
    const ss_region_t *r = &c->tab[i];
    ss_rstate *s = &c->rs[i];
    uint8_t *live = s->live, *snap = s->snap[peer];
    uint32_t k, u = s->unit, lo = 0xFFFFFFFF, hi = 0;
    int host = c->is_host;
    int w = (int)u;
    if (s->stamp != c->stamp) gather(c, i);
    c->st.runs_in++;
    s->t_in++;
    s->ver[peer]++;
    if (host && crossing) s->oseq[peer] = c->sent[peer] + 1;   /* its snapshot waits for the echo */
#define TOUCH(a, b) do { if ((a) < lo) lo = (a); if ((b) > hi) hi = (b); } while (0)
    if (full) {
        /* guest: absolute values */
        for (k = 0; k < n; k++) {
            if (!unit_present(s, off + k)) continue;
            if (live[off + k] != pl[k]) { live[off + k] = pl[k]; TOUCH(off + k, off + k + 1); }
            snap[off + k] = pl[k];
        }
    } else if (host && (r->flags & SSF_HOST_ONLY)) {
        return;  /* guests may not change it */
    } else if (r->rule == SS_SUM) {
        for (k = 0; k < n; k += u) {
            uint32_t a = off + k, d = rd_le(pl + k, w), v, mask;
            if (!unit_present(s, a)) continue;
            v = rd_le(live + a, w) + d;
            mask = w == 4 ? 0xFFFFFFFFu : ((1u << (8 * w)) - 1);
            v &= mask;   /* SSF_CLAMP0: may go negative; put_live shows 0 and keeps the deficit */
            wr_le(live + a, w, v);
            wr_le(snap + a, w, rd_le(snap + a, w) + d);
            TOUCH(a, a + u);
        }
    } else if (r->rule == SS_BITS) {
        const uint8_t *m = pl, *v = pl + n;
        for (k = 0; k < n; k++) {
            uint32_t a = off + k;
            uint8_t acc, nl, mk = m[k];
            if (s->fmap) mk &= (uint8_t)~fld_bits_in(r, s, a, off, n);   /* whole fields: below */
            if (!unit_present(s, a) || !mk) continue;
            acc = mk;
            if (host) {
                uint8_t seen = (uint8_t)(live[a] ^ snap[a]);  /* bits this guest has not seen */
                if (acc & seen) { c->st.conflicts++; s->t_conf++; }
                acc &= (uint8_t)~seen;
                if (!crossing) snap[a] = (uint8_t)((snap[a] & ~mk) | (v[k] & mk));
            } else {
                snap[a] = (uint8_t)((snap[a] & ~acc) | (v[k] & acc));
            }
            nl = (uint8_t)((live[a] & ~acc) | (v[k] & acc));
            if (nl != live[a]) { live[a] = nl; TOUCH(a, a + 1); }
        }
        /* each field wholly in the run, as one number: the sender's new value N (value bits) and old value
         * O (value ^ mask), this PC's current value cur and baseline sn */
        if (s->fmap && unit_present(s, off)) {
            uint32_t bit = off * 8;
            while (bit < (off + n) * 8) {
                int fi = s->fmap[bit];
                const ss_field_t *f;
                uint32_t N, O, M, cur, sn, res, ns;
                if (fi < 0) { bit++; continue; }
                f = &r->fields[fi];
                bit = (uint32_t)f->bit + f->width;
                if (fld_lo(f) < off || fld_hi(f) > off + n || !(M = fld_get(m, off, f))) continue;
                N = fld_get(v, off, f);
                O = N ^ M;
                cur = fld_get(live, 0, f);
                sn = fld_get(snap, 0, f);
                res = cur;
                ns = sn;
                if (f->rule == SS_FIELD_SUM) {
                    int64_t d = (int64_t)N - (int64_t)O;
                    res = fld_add(f, cur, d);
                    ns = fld_add(f, sn, d);
                } else if (f->rule == SS_FIELD_MAX) {
                    if (N > cur) res = N;
                    if (!host || !crossing) ns = N;
                } else if (host) {         /* SS_FIELD_VALUE: taken whole when nobody changed it since O */
                    if (cur == O) res = N;
                    else if (N != cur) { c->st.conflicts++; s->t_conf++; }
                    if (!crossing) ns = N;
                } else {
                    res = N;
                    ns = N;
                }
                if (res != cur) { fld_put(live, 0, f, res); TOUCH(fld_lo(f), fld_hi(f)); }
                if (ns != sn) fld_put(snap, 0, f, ns);
            }
        }
    } else if (r->rule == SS_MAX || r->rule == SS_MAX_LEX) {
        for (k = 0; k < n; k += u) {
            uint32_t a = off + k;
            int greater;
            if (!unit_present(s, a)) continue;
            greater = r->rule == SS_MAX ? rd_le(pl + k, w) > rd_le(live + a, w)
                                        : lex_greater(pl + k, live + a, u);
            if (greater) { memcpy(live + a, pl + k, u); TOUCH(a, a + u); }
            if (!host || !crossing) memcpy(snap + a, pl + k, u);
        }
    } else { /* SS_HOST_WINS: per byte, or per element with a width (taken or refused whole) */
        for (k = 0; k < n; k += u) {
            uint32_t a = off + k;
            if (!unit_present(s, a)) continue;
            if (host) {
                if (!memcmp(live + a, snap + a, u)) {
                    if (memcmp(live + a, pl + k, u)) { memcpy(live + a, pl + k, u); TOUCH(a, a + u); }
                } else if (memcmp(pl + k, snap + a, u)) {
                    c->st.conflicts++;
                    s->t_conf++;
                }
                if (!crossing) memcpy(snap + a, pl + k, u);
            } else {
                if (memcmp(live + a, pl + k, u)) { memcpy(live + a, pl + k, u); TOUCH(a, a + u); }
                memcpy(snap + a, pl + k, u);
            }
        }
    }
#undef TOUCH
    if (lo < hi) put_live(c, i, lo, hi - lo);
}

/* ---- content checks (SSF_ITEMS / SSF_CSTR, DESIGN.md section 21.2)
 * A peer's run is applied as before; then each record it touched that now holds an item id the game has no
 * row for (its tables are indexed by the id unchecked: Item_GetNameString +0x38830, the metadata lookups),
 * or a string left without a terminator, gets its old bytes back, in this PC's copy and in memory. The
 * snapshot keeps what the peer sent, so the old value goes back out as this PC's change and repairs the
 * sender's copy. Honest play never makes such a value: nothing changes for it. */
static int content_checked(const ss_region_t *r) { return (r->flags & (SSF_ITEMS | SSF_CSTR)) != 0; }

/* before the run [off, off+n): a copy of the records it touches (the whole string); NULL = not checked.
 * *fail: checked, but no memory for the copy (the run is not applied) */
static uint8_t *content_begin(ss_ctx *c, int i, uint32_t off, uint32_t n, uint32_t *a, uint32_t *b, int *fail)
{
    const ss_region_t *r = &c->tab[i];
    ss_rstate *s = &c->rs[i];
    uint8_t *old;
    *fail = 0;
    if (!content_checked(r)) return NULL;
    if (s->stamp != c->stamp) gather(c, i);
    if (r->flags & SSF_CSTR) { *a = 0; *b = s->lsize; }
    else {
        *a = off - off % SS_ITEM_BYTES;
        *b = off + n + (SS_ITEM_BYTES - (off + n) % SS_ITEM_BYTES) % SS_ITEM_BYTES;
        if (*b > s->lsize) *b = s->lsize;
    }
    if (!(old = (uint8_t *)malloc(*b - *a))) { *fail = 1; return NULL; }
    memcpy(old, s->live + *a, *b - *a);
    return old;
}

/* after the run: refused records (the string) back to their old bytes; frees old */
static void content_end(ss_ctx *c, int i, uint8_t *old, uint32_t a, uint32_t b)
{
    const ss_region_t *r = &c->tab[i];
    ss_rstate *s = &c->rs[i];
    uint32_t k, lo = 0xFFFFFFFF, hi = 0;
    if (!old) return;
    if (r->flags & SSF_CSTR) {
        if (!memchr(s->live, 0, s->lsize) && memcmp(s->live, old, s->lsize)) {
            memcpy(s->live, old, s->lsize);
            lo = 0; hi = s->lsize;
            c->st.refused++;
        }
    } else {
        for (k = a; k + SS_ITEM_BYTES <= b; k += SS_ITEM_BYTES) {
            const uint8_t *p = s->live + k;
            uint16_t w = (uint16_t)(p[0] | (p[1] << 8));
            if (!(w >> 11) || (w & 0x7FF) < SS_ITEM_IDS || !memcmp(p, old + (k - a), SS_ITEM_BYTES)) continue;
            memcpy(s->live + k, old + (k - a), SS_ITEM_BYTES);
            if (k < lo) lo = k;
            hi = k + SS_ITEM_BYTES;
            c->st.refused++;
        }
    }
    free(old);
    if (lo < hi) put_live(c, i, lo, hi - lo);   /* the run already wrote its bytes: the old ones over them */
}

/* Guest: one run of a repair (kind 2, ssx_repair_for_peer): the host's values, except where this PC has a
 * change of its own it has not sent yet (live != snapshot): such a unit keeps it by the region's rule, and
 * the next collect sends it against the repaired baseline. A host-only region takes the host's value. */
static void apply_repair_run(ss_ctx *c, int i, uint32_t off, uint32_t n, const uint8_t *pl)
{
    const ss_region_t *r = &c->tab[i];
    ss_rstate *s = &c->rs[i];
    uint8_t *live = s->live, *snap = s->snap[0];
    uint32_t k, u = s->unit, lo = 0xFFFFFFFF, hi = 0, nkeep = 0;
    uint32_t *keepv = NULL;
    uint16_t *keepf = NULL;
    int w = (int)u, plain = (r->flags & SSF_HOST_ONLY) != 0;
    if (s->stamp != c->stamp) gather(c, i);
    c->st.runs_in++;
    s->t_in++;
    s->ver[0]++;
#define TOUCH(a, b) do { if ((a) < lo) lo = (a); if ((b) > hi) hi = (b); } while (0)
    /* a field wholly in the run with a change of this PC's own keeps that value whole (read before the run) */
    if (s->fmap && !plain && unit_present(s, off)) {
        keepv = (uint32_t *)malloc(r->nfields * sizeof *keepv);
        keepf = (uint16_t *)malloc(r->nfields * sizeof *keepf);
        if (keepv && keepf)
            for (k = 0; k < r->nfields; k++) {
                const ss_field_t *f = &r->fields[k];
                uint32_t L;
                if (fld_lo(f) < off || fld_hi(f) > off + n) continue;
                L = fld_get(live, 0, f);
                if (L != fld_get(snap, 0, f)) { keepf[nkeep] = (uint16_t)k; keepv[nkeep++] = L; }
            }
    }
    for (k = 0; k < n; k += u) {
        uint32_t a = off + k;
        if (!unit_present(s, a)) continue;
        if (plain || !memcmp(live + a, snap + a, u)) {
            if (memcmp(live + a, pl + k, u)) { memcpy(live + a, pl + k, u); TOUCH(a, a + u); }
        } else if (r->rule == SS_SUM) {
            uint32_t d = rd_le(live + a, w) - rd_le(snap + a, w);
            wr_le(live + a, w, (rd_le(pl + k, w) + d) & width_mask(w));
            TOUCH(a, a + u);
        } else if (r->rule == SS_BITS) {
            uint8_t pend = (uint8_t)(live[a] ^ snap[a]), nl = (uint8_t)((pl[k] & ~pend) | (live[a] & pend));
            if (nl != live[a]) { live[a] = nl; TOUCH(a, a + 1); }
        } else if (r->rule == SS_MAX) {
            if (rd_le(pl + k, w) > rd_le(live + a, w)) { memcpy(live + a, pl + k, u); TOUCH(a, a + u); }
        } else if (r->rule == SS_MAX_LEX) {
            if (lex_greater(pl + k, live + a, u)) { memcpy(live + a, pl + k, u); TOUCH(a, a + u); }
        }   /* SS_HOST_WINS: this PC's change stands (the host takes it: its own value is the baseline now) */
        memcpy(snap + a, pl + k, u);
    }
    for (k = 0; k < nkeep; k++) {
        const ss_field_t *f = &r->fields[keepf[k]];
        if (fld_get(live, 0, f) != keepv[k]) { fld_put(live, 0, f, keepv[k]); TOUCH(fld_lo(f), fld_hi(f)); }
    }
#undef TOUCH
    free(keepv);
    free(keepf);
    if (lo < hi) put_live(c, i, lo, hi - lo);
}

static int apply_msg(ss_ctx *c, int peer, const uint8_t *msg, int len)
{
    int kind, pos = SS_HDR_BYTES, crossing = 0;
    uint32_t ack;
    if (peer < 0 || peer >= c->npeers || validate(c, msg, len, &kind, &ack) < 0) {
        c->st.rejected++;
        return -1;
    }
    if (c->is_host && kind != 0) { c->st.rejected++; return -1; }  /* guests never send fulls */
    c->st.msgs_in++;
    c->st.bytes_in += (uint32_t)len;
    if (!c->is_host) c->recv = kind == 1 ? ack : c->recv + 1;   /* a full restarts the count at the host's */
    if (!world_ready(c)) {          /* cannot touch memory: drop and resync */
        if (!c->is_host) c->need_full = 1;
        return 0;
    }
    if (c->is_host) {
        if (!c->valid[peer]) return 0;              /* its full snapshot is still pending */
        crossing = ack != c->sent[peer];
        if (crossing) c->st.echoes++;
    }
    c->stamp++;
    while (pos < len) {
        uint32_t reg, off, n;
        reg = (uint32_t)msg[pos] | ((uint32_t)msg[pos + 1] << 8);
        pos = get_varint(msg, len, pos + 2, &off);
        pos = get_varint(msg, len, pos, &n);
        if (c->rs[reg].paused && !c->is_host) {
            /* paused here: the host's value becomes the baseline, the live bytes stay as they are */
            ss_rstate *ps = &c->rs[reg];
            if (ps->stamp != c->stamp) gather(c, (int)reg);
            if (kind != 0 || c->tab[reg].rule == SS_HOST_WINS) memcpy(ps->snap[peer] + off, msg + pos, n);
            ps->ver[peer]++;
        } else if (!c->rs[reg].disabled && !c->rs[reg].paused) {
            uint32_t ca = 0, cb = 0;
            int cfail;
            uint8_t *cold = content_begin(c, (int)reg, off, n, &ca, &cb, &cfail);
            if (!cfail) {
                if (kind == 2) apply_repair_run(c, (int)reg, off, n, msg + pos);
                else apply_run(c, peer, (int)reg, off, n, msg + pos, kind == 1, crossing);
                content_end(c, (int)reg, cold, ca, cb);
            }
        }
        pos += (int)((kind == 0 && c->tab[reg].rule == SS_BITS) ? 2 * n : n);
    }
    if (kind == 1) {
        c->valid[peer] = 1;
        c->need_full = 0;
    } else if (!c->valid[peer]) {
        /* guest got deltas before any baseline: take memory as agreed from now on */
        int i;
        for (i = 0; i < c->n; i++) {
            if (c->rs[i].stamp != c->stamp) gather(c, i);
            memcpy(c->rs[i].snap[peer], c->rs[i].live, c->rs[i].lsize);
            c->rs[i].ver[peer]++;
        }
        c->valid[peer] = 1;
    }
    return 0;
}

int ssx_apply_from_peer(ss_ctx *c, int peer, const uint8_t *msg, int len)
{
    return apply_msg(c, peer, msg, len);
}

/* ------------------------------------------------------------------ local changes over a full */

/* Put region i's unsent local change (local = live before the full, old = its baseline then) back on
 * top of the full just applied (live = snap = the full). Returns the units / bits / fields kept. */
static uint32_t keep_region(ss_ctx *c, int i, const uint8_t *local, const uint8_t *old)
{
    const ss_region_t *r = &c->tab[i];
    ss_rstate *s = &c->rs[i];
    uint8_t *live = s->live;
    uint32_t u = s->unit, a, kept = 0, lo = 0xFFFFFFFF, hi = 0;
    int w = (int)u;
#define KEEP(x, y) do { if ((x) < lo) lo = (x); if ((y) > hi) hi = (y); } while (0)
    for (a = 0; a < s->lsize; a += u) {
        if (!unit_present(s, a) || !memcmp(local + a, old + a, u)) continue;
        if (r->rule == SS_SUM) {
            uint32_t d = rd_le(local + a, w) - rd_le(old + a, w);
            wr_le(live + a, w, (rd_le(live + a, w) + d) & width_mask(w));
            kept++; KEEP(a, a + u);
        } else if (r->rule == SS_MAX) {
            if (rd_le(local + a, w) > rd_le(live + a, w)) { memcpy(live + a, local + a, u); kept++; KEEP(a, a + u); }
        } else if (r->rule == SS_MAX_LEX) {
            if (lex_greater(local + a, live + a, u)) { memcpy(live + a, local + a, u); kept++; KEEP(a, a + u); }
        } else if (r->rule == SS_HOST_WINS) {
            if (!memcmp(live + a, old + a, u)) { memcpy(live + a, local + a, u); kept++; KEEP(a, a + u); }
        } else {   /* SS_BITS: the bits changed here and not by the host; fields below */
            uint8_t m = (uint8_t)((local[a] ^ old[a]) & ~(live[a] ^ old[a])), nl;
            if (s->fmap) {
                int j;
                for (j = 0; j < 8; j++) if (s->fmap[a * 8 + (uint32_t)j] >= 0) m &= (uint8_t)~(1u << j);
            }
            nl = (uint8_t)((live[a] & ~m) | (local[a] & m));
            if (nl != live[a]) { live[a] = nl; kept++; KEEP(a, a + 1); }
        }
    }
    if (s->fmap) {
        uint32_t k;
        for (k = 0; k < r->nfields; k++) {
            const ss_field_t *f = &r->fields[k];
            uint32_t L = fld_get(local, 0, f), O = fld_get(old, 0, f), F = fld_get(live, 0, f), res = F;
            if (L == O) continue;
            if (f->rule == SS_FIELD_SUM) res = fld_add(f, F, (int64_t)L - (int64_t)O);
            else if (f->rule == SS_FIELD_MAX) res = L > F ? L : F;
            else if (F == O) res = L;              /* the host kept the old value: this PC's change stands */
            if (res != F) { fld_put(live, 0, f, res); kept++; KEEP(fld_lo(f), fld_hi(f)); }
        }
    }
#undef KEEP
    if (lo < hi) put_live(c, i, lo, hi - lo);
    return kept;
}

int ssx_apply_full_keep_local(ss_ctx *c, const uint8_t *msg, int len)
{
    int kind, i, rc;
    uint32_t ack, kept = 0;
    uint8_t **local, **old;
    if (!c || c->is_host || !c->valid[0] || validate(c, msg, len, &kind, &ack) < 0 || kind != 1 || !world_ready(c))
        return c ? apply_msg(c, 0, msg, len) : -1;
    local = (uint8_t **)calloc((size_t)c->n, sizeof *local);
    old = (uint8_t **)calloc((size_t)c->n, sizeof *old);
    if (!local || !old) { free(local); free(old); return apply_msg(c, 0, msg, len); }
    c->stamp++;
    for (i = 0; i < c->n; i++) {
        ss_rstate *s = &c->rs[i];
        if (s->disabled || s->paused || (c->tab[i].flags & SSF_HOST_ONLY)) continue;
        gather(c, i);
        if (!memcmp(s->live, s->snap[0], s->lsize)) continue;
        local[i] = (uint8_t *)malloc(s->lsize);
        old[i] = (uint8_t *)malloc(s->lsize);
        if (!local[i] || !old[i]) { free(local[i]); free(old[i]); local[i] = old[i] = NULL; continue; }
        memcpy(local[i], s->live, s->lsize);
        memcpy(old[i], s->snap[0], s->lsize);
    }
    rc = apply_msg(c, 0, msg, len);
    if (rc == 0) {
        c->stamp++;
        for (i = 0; i < c->n; i++)
            if (local[i] && !c->rs[i].disabled && !c->rs[i].paused) {
                gather(c, i);   /* the full's values (deficit-aware) */
                kept += keep_region(c, i, local[i], old[i]);
            }
        c->st.kept += kept;
    }
    for (i = 0; i < c->n; i++) { free(local[i]); free(old[i]); }
    free(local);
    free(old);
    return rc;
}

void ssx_region_agree(ss_ctx *c, int region)
{
    int p;
    ss_rstate *s;
    if (!c || region < 0 || region >= c->n || !world_ready(c)) return;
    s = &c->rs[region];
    c->stamp++;
    gather(c, region);
    for (p = 0; p < c->npeers; p++) if (c->peer_on[p]) { memcpy(s->snap[p], s->live, s->lsize); s->ver[p]++; }
}

/* ------------------------------------------------------------------ held guest messages (host) */

static void drop_deferred(ss_ctx *c, int peer)
{
    ss_held **pp = &c->held, *h;
    while ((h = *pp) != NULL) {
        if (peer >= 0 && h->peer != peer) { pp = &h->next; continue; }
        *pp = h->next;
        c->heldBytes -= (uint32_t)h->len;
        c->st.deferred_lost++;
        free(h);
    }
    c->heldTail = pp;
    for (h = c->held; h; h = h->next) c->heldTail = &h->next;
    if (!c->held) c->heldTail = &c->held;
}

int ssx_defer_from_peer(ss_ctx *c, int peer, const uint8_t *msg, int len)
{
    ss_held *h;
    if (!c || !c->is_host || peer < 0 || peer >= c->npeers || !msg || len < SS_HDR_BYTES || msg[1] != 0) return -1;
    if (c->heldBytes + (uint32_t)len > SS_HELD_CAP || !(h = (ss_held *)malloc(sizeof *h + (size_t)len))) {
        c->st.deferred_lost++;
        return -1;
    }
    h->next = NULL;
    h->peer = peer;
    h->len = len;
    memcpy(h->msg, msg, (size_t)len);
    *c->heldTail = h;
    c->heldTail = &h->next;
    c->heldBytes += (uint32_t)len;
    c->st.deferred++;
    return 0;
}

int ssx_apply_deferred(ss_ctx *c)
{
    ss_held *h, *n;
    int applied = 0;
    if (!c) return 0;
    h = c->held;
    c->held = NULL;
    c->heldTail = &c->held;
    c->heldBytes = 0;
    for (; h; h = n) {
        n = h->next;
        if (c->peer_on[h->peer] && c->valid[h->peer] && apply_msg(c, h->peer, h->msg, h->len) == 0) applied++;
        else c->st.deferred_lost++;
        free(h);
    }
    return applied;
}

int ssx_deferred_count(ss_ctx *c)
{
    int k = 0;
    ss_held *h;
    for (h = c ? c->held : NULL; h; h = h->next) k++;
    return k;
}

/* Stop or resume syncing one region. While off, its bytes are neither sent nor applied. When it
 * comes back, the current memory is taken as agreed (no burst of stale changes); the host then
 * sends a full snapshot so everyone takes its values. */
void ssx_set_region_enabled(ss_ctx *c, int region, int on)
{
    ss_rstate *s;
    int p;
    if (!c || region < 0 || region >= c->n) return;
    s = &c->rs[region];
    if (s->disabled == !on) return;
    s->disabled = !on;
    /* an overdraft of the shared value does not carry into or out of a per-player one */
    if (s->deficit) memset(s->deficit, 0, s->lsize / c->tab[region].width * sizeof(uint32_t));
    if (on && world_ready(c)) {
        c->stamp++;
        gather(c, region);
        for (p = 0; p < c->npeers; p++) { memcpy(s->snap[p], s->live, s->lsize); s->ver[p]++; }
    }
}

void ssx_set_region_paused(ss_ctx *c, int region, int on)
{
    if (!c || region < 0 || region >= c->n) return;
    c->rs[region].paused = on != 0;
}

int ssx_region_index(ss_ctx *c, const char *name)
{
    int i;
    for (i = 0; c && i < c->n; i++) if (!strcmp(c->tab[i].name, name)) return i;
    return -1;
}

void ssx_region_traffic(ss_ctx *c, int region, uint32_t *runs_out, uint32_t *runs_in, uint32_t *conflicts)
{
    const ss_rstate *s = (c && region >= 0 && region < c->n) ? &c->rs[region] : NULL;
    if (runs_out) *runs_out = s ? s->t_out : 0;
    if (runs_in) *runs_in = s ? s->t_in : 0;
    if (conflicts) *conflicts = s ? s->t_conf : 0;
}

uint32_t ssx_region_deficit(ss_ctx *c, int region, uint32_t off)
{
    const ss_rstate *s = (c && region >= 0 && region < c->n) ? &c->rs[region] : NULL;
    if (!s || !s->deficit || off >= s->lsize) return 0;
    return s->deficit[off / c->tab[region].width];
}

const char *ssx_region_name(ss_ctx *c, int region)
{
    return (c && region >= 0 && region < c->n) ? c->tab[region].name : "";
}

/* ------------------------------------------------------------------ desync checks (desync.c) */

static int region_ok(const ss_ctx *c, int region) { return c && region >= 0 && region < c->n; }

uint32_t ssx_snap_version(ss_ctx *c, int peer, int region)
{
    return region_ok(c, region) && peer >= 0 && peer < c->npeers ? c->rs[region].ver[peer] : 0;
}

uint32_t ssx_snap_hash(ss_ctx *c, int peer, int region, uint32_t off, uint32_t len, uint32_t seed)
{
    const ss_region_t *r;
    const uint8_t *p;
    uint32_t h = (2166136261u ^ seed) * 16777619u, k;
    if (!region_ok(c, region) || peer < 0 || peer >= c->npeers) return 0;
    r = &c->tab[region];
    if (off > c->rs[region].lsize || len > c->rs[region].lsize - off) return 0;
    p = c->rs[region].snap[peer];
    if (has_ign(r)) for (k = off; k < off + len; k++) { h ^= (uint8_t)(p[k] & ~ign_bits(r, k)); h *= 16777619u; }
    else for (k = off; k < off + len; k++) { h ^= p[k]; h *= 16777619u; }
    return h;
}

const uint8_t *ssx_snap_bytes(ss_ctx *c, int peer, int region)
{
    return region_ok(c, region) && peer >= 0 && peer < c->npeers ? c->rs[region].snap[peer] : NULL;
}

uint32_t ssx_region_unit(ss_ctx *c, int region) { return region_ok(c, region) ? c->rs[region].unit : 1; }
int  ssx_region_paused(ss_ctx *c, int region) { return region_ok(c, region) && c->rs[region].paused; }
int  ssx_region_disabled(ss_ctx *c, int region) { return region_ok(c, region) && c->rs[region].disabled; }
uint32_t ssx_msgs_applied(ss_ctx *c) { return c ? c->recv : 0; }

int ssx_region_comparable(ss_ctx *c, int peer, int region, uint32_t guest_applied)
{
    const ss_rstate *s;
    const ss_held *h;
    uint32_t b;
    if (!region_ok(c, region) || peer < 0 || peer >= c->npeers || !c->peer_on[peer] || !c->valid[peer]) return 0;
    s = &c->rs[region];
    if (s->disabled || s->paused) return 0;
    for (b = 0; b < c->tab[region].ptr_count; b++) if (!s->present[b]) return 0;
    if (!c->is_host) return !c->need_full;
    for (h = c->held; h; h = h->next) if (h->peer == peer) return 0;   /* applied later: its snapshot lags */
    return (int32_t)(guest_applied - s->oseq[peer]) >= 0;
}

int ssx_repair_for_peer(ss_ctx *c, int peer, const uint32_t *ranges, int nranges, uint8_t *out, int cap)
{
    int64_t need = SS_HDR_BYTES;
    int k, pos, any = 0;
    if (!c || !c->is_host || peer < 0 || peer >= c->npeers || !c->peer_on[peer] || !c->valid[peer] || !out
        || nranges < 0 || (nranges && !ranges)) return -1;
    for (k = 0; k < nranges; k++) {   /* check everything first: a refused repair changes nothing */
        uint32_t reg = ranges[3 * k], off = ranges[3 * k + 1], len = ranges[3 * k + 2];
        const ss_rstate *s;
        if (reg >= (uint32_t)c->n) return -1;
        s = &c->rs[reg];
        if (!len || off > s->lsize || len > s->lsize - off || off % s->unit || len % s->unit) return -1;
        need += (int64_t)(len / s->block_bytes + 2) * 12 + len;
    }
    if (need > cap) return -1;
    if (!world_ready(c)) return 0;
    pos = put_hdr(out, cap, 2, 0);
    c->stamp++;
    for (k = 0; k < nranges; k++) {
        uint32_t reg = ranges[3 * k], a = ranges[3 * k + 1], end = a + ranges[3 * k + 2];
        ss_rstate *s = &c->rs[reg];
        if (s->disabled || s->paused) continue;
        if (s->stamp != c->stamp) gather(c, (int)reg);
        while (a < end) {
            uint32_t bend = (a / s->block_bytes + 1) * s->block_bytes, e = end < bend ? end : bend;
            if (!unit_present(s, a)) { a = e; continue; }
            out[pos] = (uint8_t)reg;
            out[pos + 1] = (uint8_t)(reg >> 8);
            pos = put_varint(out, cap, pos + 2, a);
            pos = put_varint(out, cap, pos, e - a);
            memcpy(out + pos, s->live + a, e - a);
            memcpy(s->snap[peer] + a, s->live + a, e - a);
            pos += (int)(e - a);
            s->ver[peer]++;
            s->oseq[peer] = c->sent[peer] + 1;
            s->t_out++;
            c->st.runs_out++;
            any = 1;
            a = e;
        }
    }
    if (!any) return 0;
    c->sent[peer]++;
    c->st.msgs_out++;
    c->st.bytes_out += (uint32_t)pos;
    return pos;
}

int ssx_debug_poke(ss_ctx *c, int region, uint32_t off, uint8_t xor_mask)
{
    const ss_region_t *r;
    ss_rstate *s;
    int p;
    if (!region_ok(c, region) || off >= c->rs[region].lsize || !world_ready(c)) return 0;
    r = &c->tab[region];
    s = &c->rs[region];
    xor_mask &= (uint8_t)~ign_bits(r, off);
    /* not through a write hook or an overdraft: the byte must land exactly as poked */
    if (!xor_mask || (r->flags & SSF_CUSTOM) || s->deficit) return 0;
    c->stamp++;
    gather(c, region);
    if (!unit_present(s, off)) return 0;
    s->live[off] ^= xor_mask;
    put_live(c, region, off, 1);
    for (p = 0; p < c->npeers; p++) if (c->peer_on[p]) { s->snap[p][off] ^= xor_mask; s->ver[p]++; }
    return 1;
}

/* ------------------------------------------------------------------ global API */

static ss_ctx *g_ss;

int ss_init(int is_host, uint8_t *image_base, const ss_region_t *table, int count,
            ss_ready_fn ready, void *ready_ctx)
{
    ss_shutdown();
    if (!table) { table = g_state_regions; count = STATE_REGION_COUNT; }
    g_ss = ssx_create(is_host, image_base, table, count, ready, ready_ctx);
    return g_ss != NULL;
}

void ss_shutdown(void) { ssx_destroy(g_ss); g_ss = NULL; }
void ss_set_write_hook(ss_write_fn fn, void *ctx) { if (g_ss) ssx_set_write_hook(g_ss, fn, ctx); }
void ss_reset(void) { if (g_ss) ssx_reset(g_ss); }
void ss_peer_join(int peer) { if (g_ss) ssx_peer_join(g_ss, peer); }
void ss_peer_leave(int peer) { if (g_ss) ssx_peer_leave(g_ss, peer); }
int  ss_peer_needs_full(int peer) { return g_ss ? ssx_peer_needs_full(g_ss, peer) : 0; }
int  ss_collect(uint8_t *out, int cap) { return g_ss ? ssx_collect_for_peer(g_ss, 0, out, cap) : -1; }
int  ss_collect_for_peer(int peer, uint8_t *out, int cap)
{
    return g_ss ? ssx_collect_for_peer(g_ss, peer, out, cap) : -1;
}
void ss_apply(const uint8_t *msg, int len, int from_host)
{
    if (!g_ss) return;
    if (from_host == !g_ss->is_host) apply_msg(g_ss, 0, msg, len);
}
int  ss_apply_from_peer(int peer, const uint8_t *msg, int len)
{
    return g_ss ? apply_msg(g_ss, peer, msg, len) : -1;
}
int  ss_full_snapshot(uint8_t *out, int cap) { return g_ss ? ssx_full_snapshot_for_peer(g_ss, 0, out, cap) : -1; }
int  ss_full_snapshot_for_peer(int peer, uint8_t *out, int cap)
{
    return g_ss ? ssx_full_snapshot_for_peer(g_ss, peer, out, cap) : -1;
}
int  ss_apply_full(const uint8_t *msg, int len)
{
    if (!g_ss || g_ss->is_host || len < 2 || msg[1] != 1) return -1;
    return apply_msg(g_ss, 0, msg, len);
}
int  ss_apply_full_keep_local(const uint8_t *msg, int len)
{
    if (!g_ss || g_ss->is_host || len < 2 || msg[1] != 1) return -1;
    return ssx_apply_full_keep_local(g_ss, msg, len);
}
void ss_region_agree(int region) { ssx_region_agree(g_ss, region); }
int  ss_defer_from_peer(int peer, const uint8_t *msg, int len) { return ssx_defer_from_peer(g_ss, peer, msg, len); }
int  ss_apply_deferred(void) { return ssx_apply_deferred(g_ss); }
int  ss_deferred_count(void) { return ssx_deferred_count(g_ss); }
int  ss_full_size(void) { return g_ss ? ssx_full_size(g_ss) : 0; }
int  ss_need_full(void) { return g_ss ? g_ss->need_full : 0; }
void ss_rebaseline(void) { if (g_ss) ssx_rebaseline(g_ss); }
const ss_stats *ss_get_stats(void) { return g_ss ? &g_ss->st : NULL; }
void ss_set_region_enabled(int region, int on) { if (g_ss) ssx_set_region_enabled(g_ss, region, on); }
void ss_set_region_paused(int region, int on) { if (g_ss) ssx_set_region_paused(g_ss, region, on); }
int  ss_region_index(const char *name) { return ssx_region_index(g_ss, name); }
int  ss_region_count(void) { return g_ss ? g_ss->n : 0; }
const char *ss_region_name(int region) { return ssx_region_name(g_ss, region); }
uint32_t ss_region_deficit(int region, uint32_t off) { return ssx_region_deficit(g_ss, region, off); }
ss_ctx *ss_context(void) { return g_ss; }
void ss_region_traffic(int region, uint32_t *runs_out, uint32_t *runs_in, uint32_t *conflicts)
{
    ssx_region_traffic(g_ss, region, runs_out, runs_in, conflicts);
}
