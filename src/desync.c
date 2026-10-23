/* desync.c - desync detector with automatic repair (syncguard 2026-10-22). See desync.h for the model and
 * DESIGN.md section 5 ("Desync checks") for the reasoning. No RF4S.exe address is used here: the regions are
 * state_regions.h's, compared through the state_sync engine's agreed copies; the game glue at the end only
 * calls the mod's own modules. */
#include "desync.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#define DS_MAXP          4              /* player indexes 0..3 */
#define DS_SETTLE_MS     8000           /* a check this long after a full snapshot / a repair */
#define DS_RETRY_MS      10000          /* the host was busy, or no answer */
#define DS_TIMEOUT_MS    30000          /* a report without an answer is given up */
#define DS_BUDGET        32768          /* bytes hashed per frame in the background */
#define DS_COOL_MS       10000          /* a region paused or disabled this recently is not compared */
#define DS_REPAIR_GAP_MS 10000          /* host: one repair per guest at most this often */
#define DS_RESYNC_GAP_MS 300000         /* host: one "fetch the whole world" per guest at most this often */
#define DS_REPAIR_MAX    (256 * 1024)   /* larger differences go as a full resync */
#define DS_MAX_RANGES    64
#define DS_BYTES_MAX     4096           /* host bytes per result, for the guest's log */
#define DS_BYTES_RANGE   DS_CHUNK       /* ... only for ranges up to one chunk */
#define DS_STREAK_MS     (15 * 60000)   /* a region repaired again within this counts as "keeps diverging" */
#define DS_STREAK_LOUD   3
#define DS_SKIP_LOUD     20             /* reports in a row a region could not be compared before that is logged */
#define DS_LOG_RANGES    12
#define DS_REPORT_MIN_MS 500            /* host: a guest's reports closer than this are dropped (secgame) */
#define DS_CLEAN_LOG     10             /* every Nth clean check is logged (the first one always) */

typedef struct { uint32_t ver; uint32_t nch; uint8_t ok; uint32_t *h; } ds_cache;

typedef struct {
    uint32_t lastRepair, lastResync;
    int haveRepair, haveResync, active;
    uint32_t lastReport;
    uint32_t floodLogAt;                /* secgame: last "reports too fast" line */
    uint32_t *lastAt;                  /* per region: last repair */
    uint8_t *streak, *loud;
    uint16_t *skipRun;
    uint8_t *skipLogged;
    uint32_t xsig[3];
    uint8_t xcount[3], xlogged[3];
    int tableLogged;
} ds_player;

struct ds_ctx {
    ss_ctx *e;
    int host, n;
    ds_io io;
    uint32_t sig;
    ds_cache *cache[SS_MAX_PEERS];      /* per engine peer, n entries */
    uint32_t *cool;                     /* per region: comparable again from this time */
    uint32_t every, due, now;
    int armed, coolInit;
    uint32_t id, pendId, pendAt;
    int pending, verifying, tableLogged;
    uint32_t clean;
    uint8_t **copy;                     /* guest: per region, its agreed bytes when the last report was built */
    int rr;
    uint8_t *buf;                       /* message scratch */
    int bufCap;
    ds_player pl[DS_MAXP];
    ds_stats st;
};

/* ------------------------------------------------------------------ helpers */

static void dlog(ds_ctx *d, const char *fmt, ...)
{
    char line[600];
    va_list ap;
    if (!d->io.log) return;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    d->io.log(d->io.user, line);
}

static void dtoast(ds_ctx *d, const char *fmt, ...)
{
    char line[200];
    va_list ap;
    if (!d->io.toast) return;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    d->io.toast(d->io.user, line);
}

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static void wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static void wr16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static int  late(uint32_t now, uint32_t t) { return (int32_t)(now - t) >= 0; }

/* chunk size of a region: DS_CHUNK, or the whole region when its unit does not divide it (the clock) */
static uint32_t chunk_size(ds_ctx *d, int r)
{
    uint32_t u = ssx_region_unit(d->e, r), sz = ssx_region_bytes(d->e, r);
    return (DS_CHUNK % u || sz <= DS_CHUNK) ? (sz ? sz : 1) : DS_CHUNK;
}

static uint32_t chunk_count(ds_ctx *d, int r)
{
    uint32_t cs = chunk_size(d, r), sz = ssx_region_bytes(d->e, r);
    return (sz + cs - 1) / cs;
}

uint32_t dsx_table_sig(ss_ctx *e)
{
    uint32_t h = 2166136261u;
    int r, n = ssx_region_count(e);
    for (r = 0; r < n; r++) {
        const char *s = ssx_region_name(e, r);
        uint32_t v[2], k;
        v[0] = ssx_region_bytes(e, r);
        v[1] = ssx_region_unit(e, r);
        for (; *s; s++) { h ^= (uint8_t)*s; h *= 16777619u; }
        for (k = 0; k < sizeof v; k++) { h ^= ((const uint8_t *)v)[k]; h *= 16777619u; }
    }
    return h;
}

/* make the hashes of (peer, region) current; returns the bytes hashed (0 = already current) */
static uint32_t refresh(ds_ctx *d, int peer, int r)
{
    ds_cache *c;
    uint32_t ver, k, cs, sz;
    if (!d->cache[peer]) {
        d->cache[peer] = (ds_cache *)calloc((size_t)d->n, sizeof(ds_cache));
        if (!d->cache[peer]) return 0;
    }
    c = &d->cache[peer][r];
    ver = ssx_snap_version(d->e, peer, r);
    if (c->ok && c->ver == ver) return 0;
    cs = chunk_size(d, r);
    sz = ssx_region_bytes(d->e, r);
    if (!c->h) {
        c->nch = chunk_count(d, r);
        c->h = (uint32_t *)calloc(c->nch ? c->nch : 1, sizeof(uint32_t));
        if (!c->h) return 0;
    }
    for (k = 0; k < c->nch; k++) {
        uint32_t off = k * cs, len = sz - off < cs ? sz - off : cs;
        c->h[k] = ssx_snap_hash(d->e, peer, r, off, len, ((uint32_t)r << 16) ^ k);
    }
    c->ver = ver;
    c->ok = 1;
    return sz;
}

static int buf_room(ds_ctx *d, int need)
{
    uint8_t *b;
    if (need <= d->bufCap) return 1;
    b = (uint8_t *)realloc(d->buf, (size_t)need);
    if (!b) return 0;
    d->buf = b;
    d->bufCap = need;
    return 1;
}

static int player_alloc(ds_ctx *d, int p)
{
    ds_player *q = &d->pl[p];
    if (q->lastAt) return 1;
    q->lastAt = (uint32_t *)calloc((size_t)d->n, sizeof(uint32_t));
    q->streak = (uint8_t *)calloc((size_t)d->n, 1);
    q->loud = (uint8_t *)calloc((size_t)d->n, 1);
    q->skipRun = (uint16_t *)calloc((size_t)d->n, sizeof(uint16_t));
    q->skipLogged = (uint8_t *)calloc((size_t)d->n, 1);
    return q->lastAt && q->streak && q->loud && q->skipRun && q->skipLogged;
}

static void player_free(ds_player *q)
{
    free(q->lastAt); free(q->streak); free(q->loud); free(q->skipRun); free(q->skipLogged);
    memset(q, 0, sizeof *q);
}

/* ------------------------------------------------------------------ lifecycle */

ds_ctx *dsx_create(ss_ctx *engine, int is_host, const ds_io *io)
{
    ds_ctx *d;
    if (!engine || !io) return NULL;
    d = (ds_ctx *)calloc(1, sizeof *d);
    if (!d) return NULL;
    d->e = engine;
    d->host = is_host;
    d->io = *io;
    d->n = ssx_region_count(engine);
    d->sig = dsx_table_sig(engine);
    d->every = 45000;
    d->cool = (uint32_t *)calloc((size_t)d->n, sizeof(uint32_t));
    d->copy = (uint8_t **)calloc((size_t)d->n, sizeof(uint8_t *));
    if (!d->cool || !d->copy) { dsx_destroy(d); return NULL; }
    return d;
}

void dsx_destroy(ds_ctx *d)
{
    int p, r;
    if (!d) return;
    for (p = 0; p < SS_MAX_PEERS; p++) if (d->cache[p]) { for (r = 0; r < d->n; r++) free(d->cache[p][r].h); free(d->cache[p]); }
    for (r = 0; d->copy && r < d->n; r++) free(d->copy[r]);
    for (p = 0; p < DS_MAXP; p++) player_free(&d->pl[p]);
    free(d->copy);
    free(d->cool);
    free(d->buf);
    free(d);
}

void dsx_set_interval(ds_ctx *d, uint32_t ms) { if (d) d->every = ms; }

void dsx_reset(ds_ctx *d)
{
    int p, r;
    if (!d) return;
    d->pending = d->verifying = d->armed = 0;
    for (p = 0; p < SS_MAX_PEERS; p++) if (d->cache[p]) for (r = 0; r < d->n; r++) d->cache[p][r].ok = 0;
    for (p = 0; p < DS_MAXP; p++) {
        memset(d->pl[p].xsig, 0, sizeof d->pl[p].xsig);
        memset(d->pl[p].xcount, 0, sizeof d->pl[p].xcount);
        memset(d->pl[p].xlogged, 0, sizeof d->pl[p].xlogged);
        d->pl[p].active = 0;
        if (d->pl[p].skipRun) memset(d->pl[p].skipRun, 0, (size_t)d->n * sizeof(uint16_t));
    }
}

void dsx_peer_left(ds_ctx *d, int player)
{
    if (!d || player < 0 || player >= DS_MAXP) return;
    player_free(&d->pl[player]);
}

const ds_stats *dsx_stats(ds_ctx *d) { return d ? &d->st : NULL; }

void dsx_check_soon(ds_ctx *d, uint32_t now, uint32_t delay)
{
    if (!d || d->host) return;
    if (!d->armed || (int32_t)(now + delay - d->due) < 0) d->due = now + delay;
    d->armed = 1;
}

/* every frame: regions paused or disabled lately cool down; stale hashes are refreshed within a budget,
 * so a report finds most of them current (a report refreshes the rest itself) */
void dsx_tick(ds_ctx *d, uint32_t now)
{
    uint32_t spent = 0;
    int r, k, p;
    if (!d) return;
    d->now = now;
    for (r = 0; r < d->n; r++)
        if (ssx_region_paused(d->e, r) || ssx_region_disabled(d->e, r)) d->cool[r] = now + DS_COOL_MS;
    for (k = 0; k < d->n && spent < DS_BUDGET; k++) {
        r = d->rr = (d->rr + 1) % d->n;
        if (!d->host) { if (ssx_region_comparable(d->e, 0, r, 0)) spent += refresh(d, 0, r); continue; }
        for (p = 1; p < DS_MAXP && p <= SS_MAX_PEERS; p++)
            if (d->pl[p].active && now - d->pl[p].lastReport < 3 * (d->every ? d->every : 60000))
                spent += refresh(d, p - 1, r);
    }
}

/* ------------------------------------------------------------------ guest: the report */

int dsx_guest_after_collect(ds_ctx *d, uint32_t now, int can_check)
{
    DsReportHead h;
    DsExtras x;
    int r, pos, need = (int)(sizeof h + sizeof x);
    if (!d || d->host) return 0;
    d->now = now;
    if (d->pending && late(now, d->pendAt + DS_TIMEOUT_MS)) {
        d->pending = 0;
        dlog(d, "desync: check %u got no answer; trying again", d->pendId);
        dsx_check_soon(d, now, DS_RETRY_MS);
    }
    if (d->pending || !can_check) return 0;
    if (!d->armed) { if (d->every) { d->due = now + d->every; d->armed = 1; } return 0; }
    if (!late(now, d->due)) return 0;
    for (r = 0; r < d->n; r++) need += 4 + 4 * (int)chunk_count(d, r);
    if (!buf_room(d, need)) return 0;
    pos = (int)(sizeof h + sizeof x);
    memset(&h, 0, sizeof h);
    for (r = 0; r < d->n; r++) {
        ds_cache *c;
        uint32_t k, sz;
        const uint8_t *snap;
        if (!ssx_region_comparable(d->e, 0, r, 0) || !late(now, d->cool[r])) continue;
        refresh(d, 0, r);
        if (!d->cache[0] || !d->cache[0][r].ok) continue;
        c = &d->cache[0][r];
        wr16(d->buf + pos, (uint32_t)r);
        wr16(d->buf + pos + 2, c->nch);
        pos += 4;
        for (k = 0; k < c->nch; k++, pos += 4) wr32(d->buf + pos, c->h[k]);
        /* the bytes behind these hashes, for the log when the host's differ */
        sz = ssx_region_bytes(d->e, r);
        snap = ssx_snap_bytes(d->e, 0, r);
        if (!d->copy[r]) d->copy[r] = (uint8_t *)malloc(sz);
        if (d->copy[r] && snap) memcpy(d->copy[r], snap, sz);
        h.nlisted++;
    }
    memset(&x, 0, sizeof x);
    memset(x.owner, -1, sizeof x.owner);
    if (d->io.extras) d->io.extras(d->io.user, &x);
    d->armed = d->every != 0;
    d->due = now + d->every;
    if (!h.nlisted && !x.valid) return 0;
    h.type = M_SYNCCHK;
    h.kind = DSK_REPORT;
    h.wire = DS_WIRE;
    h.id = ++d->id;
    h.applied = ssx_msgs_applied(d->e);
    h.nregions = (uint16_t)d->n;
    h.table_sig = d->sig;
    memcpy(d->buf, &h, sizeof h);
    memcpy(d->buf + sizeof h, &x, sizeof x);
    d->pending = 1;
    d->pendId = h.id;
    d->pendAt = now;
    d->st.reports++;
    d->io.send(d->io.user, 0, d->buf, pos);
    return 1;
}

/* ------------------------------------------------------------------ host: compare, answer, repair */

static void note_extra(ds_ctx *d, int pl, int k, uint32_t sig, const char *what)
{
    ds_player *q = &d->pl[pl];
    if (!sig) {
        if (q->xlogged[k]) dlog(d, "desync: player %d: %s agree again", pl + 1, k == 0 ? "monster roles" : k == 1 ? "villager scene owners" : "ground items");
        q->xsig[k] = 0; q->xcount[k] = 0; q->xlogged[k] = 0;
        return;
    }
    if (sig != q->xsig[k]) { q->xsig[k] = sig; q->xcount[k] = 1; q->xlogged[k] = 0; return; }
    if (++q->xcount[k] >= 2 && !q->xlogged[k]) {   /* the same disagreement in two reports in a row */
        q->xlogged[k] = 1;
        d->st.extra_mismatches++;
        dlog(d, "desync: player %d: %s", pl + 1, what);
    }
}

static uint32_t mix(uint32_t h, uint32_t v) { return (h ^ v) * 16777619u + 1; }

/* the non-region facts: logged only (messages own them; nothing is repaired here) */
static void host_extras(ds_ctx *d, int pl, const DsExtras *g)
{
    DsExtras h;
    char what[400];
    uint32_t sig;
    int same, c, n;
    if (!d->io.extras || !g->valid) return;
    memset(&h, 0, sizeof h);
    memset(h.owner, -1, sizeof h.owner);
    d->io.extras(d->io.user, &h);
    same = h.valid && h.room == g->room && h.place == g->place;
    /* monsters: one authority per place (monsters.c); the host knows itself and this guest */
    sig = 0;
    what[0] = 0;
    if (same && h.role && g->role) {
        int bad = (h.role == 1 && g->role == 1) ? 1
                : (h.role == 1 && g->stream_from != 0) ? 2
                : (g->role == 1 && h.stream_from != pl) ? 3
                : (h.role == 2 && g->role == 2 && h.stream_from != g->stream_from) ? 4 : 0;
        if (bad) {
            char hr[32], gr[32];
            if (h.role == 1) snprintf(hr, sizeof hr, "authority"); else snprintf(hr, sizeof hr, "mirror of player %d", h.stream_from + 1);
            if (g->role == 1) snprintf(gr, sizeof gr, "authority"); else snprintf(gr, sizeof gr, "mirror of player %d", g->stream_from + 1);
            sig = mix(mix(mix((uint32_t)bad, h.room), h.place), (uint32_t)(uint8_t)h.stream_from << 8 | (uint8_t)g->stream_from);
            snprintf(what, sizeof what, "monster roles disagree on room %u place %08X: host %s, guest %s", h.room, h.place, hr, gr);
        }
    }
    note_extra(d, pl, 0, sig, what);
    /* villager scene owners on the same room: who drives villager c here */
    sig = 0;
    n = snprintf(what, sizeof what, "villager scene owners disagree on room %u:", h.room);
    if (same)
        for (c = 1; c < 24; c++) {
            int hv = h.owner[c], gv = g->owner[c];
            if ((hv >= 0 && gv >= 0 && hv != gv) || (hv >= 0 && hv != pl && gv < 0) || (gv >= 0 && gv != 0 && hv < 0)) {
                sig = mix(sig ? sig : 1, (uint32_t)c << 16 | (uint32_t)(uint8_t)hv << 8 | (uint8_t)gv);
                if (n > 0 && n < (int)sizeof what - 40)   /* player numbers as shown (Player 1 = host), 0 = none */
                    n += snprintf(what + n, sizeof what - (size_t)n, " villager %d: host sees player %d, guest %d;", c, hv + 1, gv + 1);
            }
        }
    note_extra(d, pl, 1, sig, what);
    /* the ground-item list of the guest's place: the host's table against what the guest tracks there */
    sig = 0;
    what[0] = 0;
    if (g->gi_ok && d->io.gi_digest) {
        uint16_t cnt;
        uint32_t xr;
        if (d->io.gi_digest(d->io.user, g->room, g->place, &cnt, &xr) == 0 && (cnt != g->gi_count || xr != g->gi_xor)) {
            sig = mix(mix(mix(g->room, g->place), (uint32_t)cnt << 16 | g->gi_count), xr ^ g->gi_xor);
            snprintf(what, sizeof what, "ground items on room %u place %08X disagree: host lists %u, guest tracks %u%s",
                     g->room, g->place, cnt, g->gi_count, cnt == g->gi_count ? " (other items)" : "");
        }
    }
    note_extra(d, pl, 2, sig, what);
}

static void host_report(ds_ctx *d, int pl, const uint8_t *msg, int len, uint32_t now, int can_check)
{
    DsReportHead h;
    DsExtras gx;
    DsResultHead res;
    ds_player *q;
    uint32_t ranges[3 * DS_MAX_RANGES], total = 0, nbytes = 0;
    int nr = 0, overflow = 0, pos, rpos, peer = pl - 1, k, lines = 0, bad = 0;
    int firstReg = -1, nregs = 0, lastReg = -1;
    uint8_t *rep = NULL;
    int replen = 0;
    if (pl < 1 || pl >= DS_MAXP || peer >= SS_MAX_PEERS || len < (int)(sizeof h + sizeof gx)) return;
    memcpy(&h, msg, sizeof h);
    memcpy(&gx, msg + sizeof h, sizeof gx);
    if (h.wire != DS_WIRE || !player_alloc(d, pl)) return;
    q = &d->pl[pl];
    /* secgame: a guest checks every 5 s at the most (desync_init); each report makes the host hash its regions
     * and answer with up to DS_BYTES_MAX bytes and a toast, so a flood of them is not answered (DESIGN.md 21.2) */
    if (q->active && now - q->lastReport < DS_REPORT_MIN_MS) {
        if (!q->floodLogAt || now - q->floodLogAt >= 10000) {
            q->floodLogAt = now ? now : 1;
            dlog(d, "desync: player %d sends checks faster than one per %u ms; the extra ones are not answered", pl + 1, DS_REPORT_MIN_MS);
        }
        return;
    }
    q->active = 1;
    q->lastReport = now;
    d->st.reports++;
    memset(&res, 0, sizeof res);
    res.type = M_SYNCCHK;
    res.kind = DSK_RESULT;
    res.wire = DS_WIRE;
    res.id = h.id;
    if (!buf_room(d, (int)sizeof res + DS_MAX_RANGES * 12 + DS_BYTES_MAX)) return;
    if (h.nregions != d->n || h.table_sig != d->sig) bad = 1;
    else if (!can_check) {
        res.status = DSR_BUSY;
        d->st.busy++;
    }
    pos = (int)(sizeof h + sizeof gx);
    rpos = (int)sizeof res;
    while (!bad && !(res.status & DSR_BUSY) && pos + 4 <= len) {
        int r = rd16(msg + pos);
        uint32_t nch = rd16(msg + pos + 2), c, cs;
        const uint8_t *gh = msg + pos + 4;
        if (r >= d->n || nch != chunk_count(d, r) || pos + 4 + 4 * (int)nch > len) { bad = 1; break; }
        pos += 4 + 4 * (int)nch;
        if (!ssx_region_comparable(d->e, peer, r, h.applied) || !late(now, d->cool[r])) {
            res.skipped++;
            if (++q->skipRun[r] >= DS_SKIP_LOUD && !q->skipLogged[r]) {
                q->skipLogged[r] = 1;
                dlog(d, "desync: player %d: %s could not be compared in %d checks in a row (always in flight or paused)",
                     pl + 1, ssx_region_name(d->e, r), DS_SKIP_LOUD);
            }
            continue;
        }
        q->skipRun[r] = 0;
        refresh(d, peer, r);
        if (!d->cache[peer] || !d->cache[peer][r].ok) { res.skipped++; continue; }
        res.compared++;
        cs = chunk_size(d, r);
        for (c = 0; c < nch; c++) {
            uint32_t off = c * cs, sz = ssx_region_bytes(d->e, r), ln = sz - off < cs ? sz - off : cs;
            if (rd32(gh + 4 * c) == d->cache[peer][r].h[c]) continue;
            if (r != lastReg) { nregs++; lastReg = r; if (firstReg < 0) firstReg = r; }
            total += ln;
            if (nr && ranges[3 * (nr - 1)] == (uint32_t)r && ranges[3 * (nr - 1) + 1] + ranges[3 * (nr - 1) + 2] == off)
                ranges[3 * (nr - 1) + 2] += ln;   /* the next chunk: one range */
            else if (nr < DS_MAX_RANGES) { ranges[3 * nr] = (uint32_t)r; ranges[3 * nr + 1] = off; ranges[3 * nr + 2] = ln; nr++; }
            else overflow = 1;
        }
    }
    if (bad) {
        res.status = DSR_TABLE;
        if (!q->tableLogged) { q->tableLogged = 1; dlog(d, "desync: player %d's region table differs from the host's; not compared", pl + 1); }
    }
    d->st.compared += res.compared;
    d->st.skipped += res.skipped;
    if (!bad && !(res.status & DSR_BUSY)) host_extras(d, pl, &gx);
    /* the differing ranges, with the host's agreed bytes for small ones (before the repair changes them) */
    for (k = 0; k < nr; k++) {
        uint32_t r = ranges[3 * k], off = ranges[3 * k + 1], ln = ranges[3 * k + 2];
        const uint8_t *snap = ssx_snap_bytes(d->e, peer, (int)r);
        uint32_t nb = (ln <= DS_BYTES_RANGE && nbytes + ln <= DS_BYTES_MAX && snap) ? ln : 0;
        wr16(d->buf + rpos, r);
        wr32(d->buf + rpos + 2, off);
        wr32(d->buf + rpos + 6, ln);
        wr16(d->buf + rpos + 10, nb);
        if (nb) memcpy(d->buf + rpos + 12, snap + off, nb);
        rpos += 12 + (int)nb;
        nbytes += nb;
        if (lines++ < DS_LOG_RANGES)
            dlog(d, "desync: player %d: %s +0x%X..+0x%X (%u B) differs (guest had applied %u host messages)",
                 pl + 1, ssx_region_name(d->e, (int)r), off, off + ln - 1, ln, h.applied);
    }
    if (nr > DS_LOG_RANGES) dlog(d, "desync: player %d: ... %d more ranges", pl + 1, nr - DS_LOG_RANGES);
    res.ndiff = (uint16_t)nr;
    if (nr) {
        d->st.mismatches += (uint32_t)nr;
        /* a region that diverges again soon after its repair is a bug signal: said loudly once, repaired anyway */
        for (k = 0; k < nr; k++) {
            uint32_t r = ranges[3 * k];
            if (k && ranges[3 * (k - 1)] == r) continue;
            q->streak[r] = (uint8_t)((q->lastAt[r] && now - q->lastAt[r] < DS_STREAK_MS) ? (q->streak[r] < 255 ? q->streak[r] + 1 : 255) : 1);
            q->lastAt[r] = now ? now : 1;
            if (q->streak[r] >= DS_STREAK_LOUD && !q->loud[r]) {
                q->loud[r] = 1;
                dlog(d, "desync: *** BUG SIGNAL *** player %d: %s keeps diverging (%u times within %u minutes); something "
                     "changes it outside the sync. Still repaired every time.", pl + 1, ssx_region_name(d->e, (int)r),
                     q->streak[r], DS_STREAK_MS / 60000);
            }
        }
        if (overflow || total > DS_REPAIR_MAX) replen = -1;
        else if (q->haveRepair && now - q->lastRepair < DS_REPAIR_GAP_MS) res.status |= DSR_LIMITED;
        else {
            int cap = (int)total + nr * 64 + 64;
            rep = (uint8_t *)malloc((size_t)cap);
            replen = rep ? ssx_repair_for_peer(d->e, peer, ranges, nr, rep, cap) : -1;
            if (replen > 0) { res.status |= DSR_REPAIRED; q->haveRepair = 1; q->lastRepair = now; d->st.repairs++; }
        }
        if (replen < 0) {   /* not as a repair: the whole world, rate-limited */
            if (!q->haveResync || now - q->lastResync >= DS_RESYNC_GAP_MS) {
                res.status |= DSR_RESYNC; q->haveResync = 1; q->lastResync = now; d->st.resyncs++;
                dlog(d, "desync: player %d: %d range(s), %u bytes%s: the guest fetches the whole world", pl + 1, nr, total,
                     overflow ? " and more" : "");
            } else res.status |= DSR_LIMITED;
        }
        if (res.status & DSR_LIMITED) d->st.limited++;
        dtoast(d, "World out of sync with Player %d: %s%s \xE2\x80\x94 %s", pl + 1, ssx_region_name(d->e, firstReg),
               nregs > 1 ? " and more" : "", (res.status & (DSR_REPAIRED | DSR_RESYNC)) ? "repairing" : "repair shortly");
    }
    memcpy(d->buf, &res, sizeof res);
    d->st.results++;
    d->io.send(d->io.user, pl, d->buf, rpos);   /* first: its bytes are the state before the repair */
    if (rep && replen > 0) d->io.send_repair(d->io.user, pl, rep, replen);
    free(rep);
}

/* ------------------------------------------------------------------ guest: the answer */

static void hexs(char *out, size_t n, const uint8_t *p, uint32_t len)
{
    uint32_t k;
    size_t o = 0;
    out[0] = 0;
    for (k = 0; k < len && o + 4 < n; k++) o += (size_t)snprintf(out + o, n - o, "%02X%s", p[k], k + 1 < len ? " " : "");
}

static void guest_result(ds_ctx *d, const uint8_t *msg, int len, uint32_t now)
{
    DsResultHead res;
    int pos = (int)sizeof res, k, lines = 0, firstReg = -1, more = 0;
    if (len < (int)sizeof res) return;
    memcpy(&res, msg, sizeof res);
    if (res.wire != DS_WIRE || !d->pending || res.id != d->pendId) return;   /* an answer to a check given up */
    d->pending = 0;
    d->st.results++;
    d->st.compared += res.compared;
    d->st.skipped += res.skipped;
    if (res.status & DSR_TABLE) {
        if (!d->tableLogged) { d->tableLogged = 1; dlog(d, "desync: the host's region table differs from this one (another mod build?); checks are off"); }
        d->armed = 0;
        d->every = 0;
        return;
    }
    if (res.status & DSR_BUSY) { d->st.busy++; dsx_check_soon(d, now, DS_RETRY_MS); return; }
    if (!res.ndiff) {
        if (d->verifying) dlog(d, "desync: check %u: in sync again after the repair (%u regions compared)", res.id, res.compared);
        else if (d->clean++ % DS_CLEAN_LOG == 0)
            dlog(d, "desync: check %u: %u regions agree with the host (%u not compared now)", res.id, res.compared, res.skipped);
        d->verifying = 0;
        return;
    }
    d->st.mismatches += res.ndiff;
    d->clean = 0;
    for (k = 0; k < res.ndiff && pos + 12 <= len; k++) {
        uint32_t r = rd16(msg + pos), off = rd32(msg + pos + 2), ln = rd32(msg + pos + 6), nb = rd16(msg + pos + 10);
        const uint8_t *hb = msg + pos + 12;
        const char *nm = ssx_region_name(d->e, (int)r);
        if (pos + 12 + (int)nb > len) break;
        pos += 12 + (int)nb;
        if (firstReg < 0) firstReg = (int)r; else if ((int)r != firstReg) more = 1;
        if (lines++ >= DS_LOG_RANGES) continue;
        dlog(d, "desync: %s +0x%X..+0x%X (%u B) differs from the host", nm, off, off + ln - 1, ln);
        /* both values, byte runs that differ (this PC's bytes as they were when the report was built) */
        if (nb && (int)r < d->n && d->copy[r] && off + nb <= ssx_region_bytes(d->e, (int)r)) {
            const uint8_t *mine = d->copy[r] + off;
            uint32_t a = 0, runs = 0;
            while (a < nb && runs < 8) {
                uint32_t b, e;
                char hs[3 * 16 + 1], ms[3 * 16 + 1];
                if (hb[a] == mine[a]) { a++; continue; }
                b = a;
                while (a < nb && (hb[a] != mine[a] || (a + 1 < nb && hb[a + 1] != mine[a + 1]))) a++;
                e = a - b > 16 ? 16 : a - b;
                hexs(hs, sizeof hs, hb + b, e);
                hexs(ms, sizeof ms, mine + b, e);
                dlog(d, "desync:   +0x%X (%u B): host %s%s / here %s", off + b, a - b, hs, a - b > e ? " ..." : "", ms);
                runs++;
            }
        }
    }
    if (res.ndiff > DS_LOG_RANGES) dlog(d, "desync: ... %d more ranges", res.ndiff - DS_LOG_RANGES);
    if (firstReg >= 0)
        dtoast(d, "World out of sync: %s%s \xE2\x80\x94 %s", ssx_region_name(d->e, firstReg), more ? " and more" : "",
               (res.status & (DSR_REPAIRED | DSR_RESYNC)) ? "repairing" : "repair shortly");
    if (res.status & DSR_RESYNC) {
        dlog(d, "desync: fetching the whole world from the host");
        d->st.resyncs++;
        if (d->io.resync) d->io.resync(d->io.user);
    } else if (res.status & DSR_REPAIRED) {
        dlog(d, "desync: the host resends %d range(s); checking again in %u s", res.ndiff, DS_SETTLE_MS / 1000);
        d->st.repairs++;
        d->verifying = 1;
        dsx_check_soon(d, now, DS_SETTLE_MS);
    } else if (res.status & DSR_LIMITED) {
        d->st.limited++;
        dsx_check_soon(d, now, DS_REPAIR_GAP_MS + 1000);
    }
}

void dsx_on_message(ds_ctx *d, int player, const uint8_t *msg, int len, uint32_t now, int can_check)
{
    if (!d || len < 2 || msg[0] != M_SYNCCHK) return;
    d->now = now;
    if (d->host && msg[1] == DSK_REPORT) host_report(d, player, msg, len, now, can_check);
    else if (!d->host && msg[1] == DSK_RESULT && player == 0) guest_result(d, msg, len, now);
}

/* ------------------------------------------------------------------ game glue (mp.c) */
#ifndef DESYNC_OFFLINE
#include <windows.h>
#include "patch.h"
#include "proto.h"
#include "hud.h"
#include "rf4s.h"
#include "grounditems.h"

int  mp_world_ready(void);
int  mp_sync_settled(void);     /* mp.c: no night, lone night, morning or resync in progress */
void mp_resync_now(void);
void mp_world_send(int peer, const void *msg, int len);
int  ss_deferred_count(void);
int  ss_need_full(void);

static ds_ctx  *s_d;
static int      s_guest;
static struct { char region[48]; uint32_t off; uint8_t x; uint32_t repeatMs; int on, done; uint32_t at, syncedAt; } s_poke;

static void g_send(void *u, int player, const void *msg, int len) { (void)u; mp_world_send(player, msg, len); }
static void g_send_repair(void *u, int player, const void *ssmsg, int len)
{
    uint8_t *b = (uint8_t *)malloc((size_t)len + 1);
    (void)u;
    if (!b) return;
    b[0] = M_DELTA;
    memcpy(b + 1, ssmsg, (size_t)len);
    mp_world_send(player, b, len + 1);
    free(b);
}
static void g_log(void *u, const char *line) { (void)u; mp_log("%s", line); }
static void g_toast(void *u, const char *line) { (void)u; hud_toast(line); }
static void g_resync(void *u) { (void)u; mp_resync_now(); }
static void g_extras(void *u, DsExtras *x)
{
    int sf = -1, c;
    (void)u;
    if (!mp_world_ready()) return;
    x->valid = 1;
    x->room = RF4V(uint16_t, RVA_g_currentRoomId);
    x->place = monsters_place_key();
    x->role = (uint8_t)monsters_place_role(&sf);
    x->stream_from = (int8_t)sf;
    for (c = 1; c < 24; c++) x->owner[c] = (int8_t)npcs_scene_owner((uint16_t)c);
    x->gi_ok = grounditems_place_digest(x->room, x->place, &x->gi_count, &x->gi_xor) == 0;
}
static int g_gi(void *u, uint16_t room, uint32_t place, uint16_t *count, uint32_t *xr)
{
    (void)u;
    return grounditems_place_digest(room, place, count, xr);
}

void desync_init(const char *ini, int is_guest)
{
    ds_io io;
    char buf[96];
    int every;
    memset(&io, 0, sizeof io);
    io.send = g_send; io.send_repair = g_send_repair; io.log = g_log; io.toast = g_toast; io.resync = g_resync;
    io.extras = g_extras; io.gi_digest = g_gi;
    s_guest = is_guest;
    s_d = dsx_create(ss_context(), !is_guest, &io);
    if (!s_d) { mp_log("desync checks: not available"); return; }
    if (GetEnvironmentVariableA("RF4MP_DESYNC_EVERY", buf, sizeof buf)) every = atoi(buf);
    else every = (int)GetPrivateProfileIntA("mp", "desync_every", 45, ini);
    if (every < 0) every = 0;
    if (every && every < 5) every = 5;
    dsx_set_interval(s_d, (uint32_t)every * 1000u);
    /* RF4MP_DESYNC_TEST=region[:offset[:xor[:repeat_s]]]: 20 s after this PC shares a world, flip that byte
     * here without the engine knowing (a silent divergence), once or every repeat_s seconds */
    if (GetEnvironmentVariableA("RF4MP_DESYNC_TEST", buf, sizeof buf)) {
        char *p = strchr(buf, ':');
        if (p) *p++ = 0;
        snprintf(s_poke.region, sizeof s_poke.region, "%s", buf);
        s_poke.off = p ? (uint32_t)strtoul(p, &p, 0) : 0;
        s_poke.x = (uint8_t)((p && *p == ':') ? strtoul(p + 1, &p, 0) : 1);
        s_poke.repeatMs = (p && *p == ':') ? (uint32_t)strtoul(p + 1, NULL, 0) * 1000u : 0;
        if (!s_poke.x) s_poke.x = 1;
        s_poke.on = 1;
        mp_log("desync test: %s byte +0x%X ^ 0x%02X%s", s_poke.region, s_poke.off, s_poke.x, s_poke.repeatMs ? " (repeating)" : "");
    }
    mp_log("desync checks: every %d s%s", every, every ? "" : " (off)");
}

int desync_on_message(int peer, const uint8_t *msg, int len)
{
    int can;
    if (len < 1 || msg[0] != M_SYNCCHK) return 0;
    if (!s_d) return 1;
    can = s_guest || (mp_peer_synced(peer) && mp_world_ready() && mp_sync_settled() && ss_deferred_count() == 0);
    dsx_on_message(s_d, s_guest ? 0 : peer, msg, len, GetTickCount(), can);
    return 1;
}

static void poke_tick(uint32_t now)
{
    int synced = s_guest ? mp_peer_synced(0) : mp_session_running(), r;
    if (!s_poke.on || s_poke.done) return;
    if (!synced) { s_poke.syncedAt = 0; return; }
    if (!s_poke.syncedAt) { s_poke.syncedAt = now; s_poke.at = now + 20000; return; }
    if (!late(now, s_poke.at)) return;
    r = ss_region_index(s_poke.region);
    if (r >= 0 && ssx_debug_poke(ss_context(), r, s_poke.off, s_poke.x))
        mp_log("desync test: flipped %s byte +0x%X by 0x%02X here, unknown to the sync", s_poke.region, s_poke.off, s_poke.x);
    else mp_log("desync test: could not flip %s +0x%X (unknown region, out of range, own bits, a hooked or overdraft region, not loaded)",
                s_poke.region, s_poke.off);
    if (s_poke.repeatMs) s_poke.at = now + s_poke.repeatMs; else s_poke.done = 1;
}

void desync_tick(void)
{
    static int wasReady;
    int ready = mp_world_ready();
    uint32_t now = GetTickCount();
    if (!s_d) return;
    if (ready != wasReady) { wasReady = ready; dsx_reset(s_d); s_poke.done = 0; s_poke.syncedAt = 0; }
    if (!ready) return;
    dsx_tick(s_d, now);
    poke_tick(now);
}

void desync_after_collect(void)
{
    int can;
    if (!s_d || !s_guest) return;
    can = mp_peer_synced(0) && mp_world_ready() && mp_sync_settled() && !mp_local_scene(1) && !ss_need_full();
    dsx_guest_after_collect(s_d, GetTickCount(), can);
}

void desync_on_full_applied(void)
{
    if (s_d && s_guest) dsx_check_soon(s_d, GetTickCount(), DS_SETTLE_MS);
}

void desync_player_left(int player) { dsx_peer_left(s_d, player); }
int desync_stats_copy(ds_stats *out)
{
    const ds_stats *st = s_d ? dsx_stats(s_d) : NULL;
    if (!st) return 0;
    *out = *st;
    return 1;
}
#endif
