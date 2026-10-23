/* sessrep_logic.h - the session summary's book and its text (DESIGN.md section 16b, "Session summary").
 * sessrep.c keeps one SrSession per session: the players seen (polled), and counters fed by every log
 * line (mp_log's tap: sr_classify / sr_on_line); sr_format writes the fixed "key: value" text of
 * <game>\rf4mp\logs\session_<role>_<yyyymmdd_hhmmss>.txt. sr_retire picks the oldest summaries past the
 * kept count. Pure logic, no game memory: tests/sessrep_test.c runs it offline (also over real logs). */
#pragma once
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SR_FORMAT   1
#define SR_PLAYERS  4
#define SR_EX       4      /* example lines per counter: the first SR_EX-1 and the latest */
#define SR_LINE     200
#define SR_REGIONS  24
#define SR_KEEP     20     /* summaries kept in rf4mp\logs (every role together) */

/* what a log line counts as (sr_classify); the key is the summary's */
enum {
    SRC_FAULT,           /* "FAULT in <module> (<feature>): ..." (a guard switched a feature off) */
    SRC_FAULT_RESTART,   /* "fault guard: ... runs again" */
    SRC_DISABLED,        /* "DISABLED <feature> (<module>): ..." (unexpected game bytes after the install) */
    SRC_UNEXPECTED,      /* any other line saying "unexpected" (bytes, code, reply) */
    SRC_DESYNC_DIFF,     /* "desync: [player N: ]<region> +0x..+0x.. (n B) differs ..." */
    SRC_DESYNC_BUG,      /* "desync: *** BUG SIGNAL *** ... keeps diverging" */
    SRC_DESYNC_TABLE,    /* "region table differs" (another build?) */
    SRC_RESYNC,          /* a full snapshot asked for (guest: why; host: "player N asks for the world again") */
    SRC_LINK_QUIET,      /* "link to player N quiet for ..." */
    SRC_LINK_BACK,       /* "link to player N back after M ms" */
    SRC_PLAYER_LEFT,     /* "player N left (reason R)" */
    SRC_SCENE_ELSEWHERE, /* "events: ...; skipped here" (a scene that runs on another PC only) */
    SRC_SCENE_TIMEOUT,   /* a scene token or pay-once answer that never came, a stuck or dropped scene */
    SRC_SCENE_REFUSED,   /* "events: ... refused" */
    SRC_LOCK_TIMEOUT,    /* "locks: no answer from the host", "box screen N never opened" */
    SRC_LIFT_RELEASED,   /* "chests: granted lift ... not possible any more" */
    SRC_ITEM_LOST,       /* "did not fit anywhere and is lost" */
    SRC_JOIN_FAIL,       /* a join that did not work (boot join, from the title, the host refused, ...) */
    SRC_VERSION,         /* "Different mod versions" */
    SRC_LEAVE,           /* "<why>: leaving the session", "the host left" (the end reason) */
    SRC_N
};

static const char *const k_srKey[SRC_N] = {
    "faults", "fault_restarts", "disabled_later", "unexpected", "desync_differences", "desync_bug_signals",
    "desync_table_differs", "resyncs", "link_drops", "link_returns", "players_left", "scenes_elsewhere",
    "scene_timeouts", "scenes_refused", "lock_timeouts", "lift_claims_released", "items_lost",
    "join_failures", "version_mismatch", "leaves"
};

typedef struct {
    uint32_t count;
    uint8_t  nex;
    char     at[SR_EX][12];    /* hh:mm:ss */
    char     ex[SR_EX][SR_LINE];
} SrCounter;

typedef struct {
    uint8_t  seen, present;
    char     name[32];
    char     first_join[12], last_leave[12];
    uint16_t joins, leaves;
    int      left_reason;      /* the last "player N left (reason R)", -1 none */
    uint16_t drops, returns;
    uint32_t longest_drop_ms;  /* the longest "back after" */
    uint32_t longest_quiet_ms; /* the longest silence seen by the poll (also a drop that never came back) */
} SrPlayer;

typedef struct {
    int      open, ended;
    char     role[16], build[80];
    char     started[24], stamp[20];   /* "2026-10-22 18:03:11", "20261022_180311" */
    char     ended_at[24], end_reason[96], end_hint[96];
    char     self_name[32];
    int      self_index;
    SrPlayer p[SR_PLAYERS];
    SrCounter c[SRC_N];
    struct { char name[40]; uint32_t n; } region[SR_REGIONS];
    int      nregion;
    uint32_t region_other;     /* differences in regions past SR_REGIONS names */
} SrSession;

/* what sessrep.c reads at write time */
typedef struct {
    char     written[24];
    uint32_t length_s;
    int      have_desync;
    uint32_t ds_reports, ds_results, ds_compared, ds_skipped, ds_mismatches, ds_repairs, ds_resyncs, ds_limited, ds_busy, ds_extra;
    char     archipelago[200];  /* apsession_status, "" none */
    int      nbook;
    char     book[16][SR_LINE]; /* the fault book (F9 panel's lines), "[off] " marks one that is off now */
    int      book_off, book_startup;
    char     stats[2048];       /* the session stats' stat.* lines (stats.c, CRLF), "" none */
} SrFacts;

static __inline void sr_copy(char *d, int n, const char *s)
{
    int i = 0;
    if (n <= 0) return;
    if (s) for (; s[i] && i < n - 1; i++) d[i] = (s[i] == '\r' || s[i] == '\n') ? ' ' : s[i];
    d[i] = 0;
}

static __inline int sr_starts(const char *s, const char *p) { return !strncmp(s, p, strlen(p)); }

/* "player 2 ..." after prefix p at the start of s, or found anywhere when p is NULL: the number, else 0 */
static __inline int sr_player_after(const char *s, const char *p)
{
    const char *q = strstr(s, p);
    if (!q) return 0;
    q += strlen(p);
    return (*q >= '1' && *q <= '9') ? atoi(q) : 0;
}

/* The line's kind, -1 = nothing to count. `line` is the text without the "[ms] " prefix. */
static __inline int sr_classify(const char *s)
{
    if (sr_starts(s, "FAULT in ")) return SRC_FAULT;
    if (sr_starts(s, "fault guard: ") && strstr(s, "runs again")) return SRC_FAULT_RESTART;
    if (sr_starts(s, "DISABLED ")) return SRC_DISABLED;
    if (sr_starts(s, "desync: ")) {
        if (strstr(s, "*** BUG SIGNAL ***")) return SRC_DESYNC_BUG;
        if (strstr(s, "region table differs")) return SRC_DESYNC_TABLE;
        if (strstr(s, " differs") && strstr(s, " +0x") && s[8] != ' ') return SRC_DESYNC_DIFF;
        return -1;   /* "fetching the whole world": the guest's own "asking the host ..." line counts it */
    }
    if (strstr(s, "asking the host for a full snapshot") || strstr(s, "asks for the world again")) return SRC_RESYNC;
    if (sr_starts(s, "link to player ")) {
        if (strstr(s, " quiet for ")) return SRC_LINK_QUIET;
        if (strstr(s, " back after ")) return SRC_LINK_BACK;
        return -1;
    }
    if (sr_starts(s, "player ") && strstr(s, " left (reason ")) return SRC_PLAYER_LEFT;
    if (sr_starts(s, "events: ")) {
        if (strstr(s, "; skipped here") && !strstr(s, " op ")) return SRC_SCENE_ELSEWHERE;
        if (strstr(s, "no answer from the host") || strstr(s, "never reported done") || strstr(s, "table full")
            || (strstr(s, "deferred scene") && strstr(s, "dropped")) || (strstr(s, "skipped intro") && strstr(s, " stuck ")))
            return SRC_SCENE_TIMEOUT;
        if (strstr(s, " refused")) return SRC_SCENE_REFUSED;
    }
    if (sr_starts(s, "locks: ") && (strstr(s, "no answer from the host") || strstr(s, "never opened"))) return SRC_LOCK_TIMEOUT;
    if (sr_starts(s, "chests: granted lift") && strstr(s, "not possible any more")) return SRC_LIFT_RELEASED;
    if (strstr(s, "did not fit anywhere and is lost")) return SRC_ITEM_LOST;
    if (sr_starts(s, "joining failed") || sr_starts(s, "the host refused") || sr_starts(s, "the session is full")
        || sr_starts(s, "could not reach the host") || sr_starts(s, "the host left while sending")
        || sr_starts(s, "no save folder within") || strstr(s, "reply named player index")
        || (sr_starts(s, "joining from the title: ") && (strstr(s, "did not answer") || strstr(s, "refused")
            || strstr(s, "is full") || strstr(s, "before the checks passed") || strstr(s, "not understood")
            || strstr(s, "while connecting"))))
        return SRC_JOIN_FAIL;
    if (strstr(s, "Different mod versions")) return SRC_VERSION;
    if (strstr(s, ": leaving the session") || sr_starts(s, "the host left")) return SRC_LEAVE;
    if (strstr(s, "unexpected")) return SRC_UNEXPECTED;
    return -1;
}

/* The region of a SRC_DESYNC_DIFF line into out ("" when the shape is not the expected one). */
static __inline void sr_desync_region(const char *s, char *out, int n)
{
    const char *p = s + 8, *e;   /* after "desync: " */
    int k;
    out[0] = 0;
    if (sr_starts(p, "player ")) { p = strstr(p, ": "); if (!p) return; p += 2; }
    e = strstr(p, " +0x");
    if (!e || e == p || memchr(p, ' ', e - p)) return;
    k = (int)(e - p) < n - 1 ? (int)(e - p) : n - 1;
    memcpy(out, p, k);
    out[k] = 0;
}

static __inline void sr_example(SrCounter *c, const char *hms, const char *line)
{
    int k = c->nex < SR_EX ? c->nex++ : SR_EX - 1;   /* the first SR_EX-1 stay; the last slot is the latest */
    sr_copy(c->at[k], sizeof c->at[k], hms);
    sr_copy(c->ex[k], sizeof c->ex[k], line);
}

static __inline void sr_open(SrSession *s, const char *role, const char *build, const char *started, const char *stamp)
{
    int i;
    memset(s, 0, sizeof *s);
    s->open = 1;
    s->self_index = -1;
    for (i = 0; i < SR_PLAYERS; i++) s->p[i].left_reason = -1;
    sr_copy(s->role, sizeof s->role, role);
    sr_copy(s->build, sizeof s->build, build);
    sr_copy(s->started, sizeof s->started, started);
    sr_copy(s->stamp, sizeof s->stamp, stamp);
}

/* One log line (no "[ms] " prefix) at hh:mm:ss. Returns its kind (-1 nothing). */
static __inline int sr_on_line(SrSession *s, const char *line, const char *hms)
{
    int k = sr_classify(line), pl;
    if (k < 0 || !s->open || s->ended) return k;
    s->c[k].count++;
    sr_example(&s->c[k], hms, line);
    switch (k) {
    case SRC_DESYNC_DIFF: {
        char r[40];
        int i;
        sr_desync_region(line, r, sizeof r);
        if (!r[0]) break;
        for (i = 0; i < s->nregion && strcmp(s->region[i].name, r); i++) {}
        if (i < s->nregion) s->region[i].n++;
        else if (s->nregion < SR_REGIONS) { sr_copy(s->region[s->nregion].name, 40, r); s->region[s->nregion++].n = 1; }
        else s->region_other++;
        break;
    }
    case SRC_LINK_QUIET:
        pl = sr_player_after(line, "link to player ");
        if (pl >= 1 && pl <= SR_PLAYERS) s->p[pl - 1].drops++;
        break;
    case SRC_LINK_BACK: {
        const char *q = strstr(line, " back after ");
        pl = sr_player_after(line, "link to player ");
        if (pl >= 1 && pl <= SR_PLAYERS && q) {
            uint32_t ms = (uint32_t)strtoul(q + 12, NULL, 10);
            s->p[pl - 1].returns++;
            if (ms > s->p[pl - 1].longest_drop_ms) s->p[pl - 1].longest_drop_ms = ms;
        }
        break;
    }
    case SRC_PLAYER_LEFT: {
        const char *q = strstr(line, " left (reason ");
        pl = sr_player_after(line, "player ");
        if (pl >= 1 && pl <= SR_PLAYERS && q) s->p[pl - 1].left_reason = atoi(q + 14);
        break;
    }
    case SRC_LEAVE: {
        const char *q = strstr(line, ": leaving the session");
        if (q) {
            char why[96];
            int n = (int)(q - line) < (int)sizeof why - 1 ? (int)(q - line) : (int)sizeof why - 1;
            memcpy(why, line, n);
            why[n] = 0;
            sr_copy(s->end_hint, sizeof s->end_hint, why);
        } else sr_copy(s->end_hint, sizeof s->end_hint, "the host left");
        break;
    }
    case SRC_JOIN_FAIL:
        sr_copy(s->end_hint, sizeof s->end_hint, line);
        break;
    }
    return k;
}

/* The poll (every half second): player i is in the session now or not; name may be "" (unknown yet). */
static __inline void sr_player(SrSession *s, int i, int present, const char *name, const char *hms)
{
    SrPlayer *p;
    if (!s->open || i < 0 || i >= SR_PLAYERS) return;
    p = &s->p[i];
    if (name && name[0]) sr_copy(p->name, sizeof p->name, name);
    if (present && !p->present) {
        p->present = 1;
        p->joins++;
        if (!p->seen) sr_copy(p->first_join, sizeof p->first_join, hms);
        p->seen = 1;
    } else if (!present && p->present) {
        p->present = 0;
        p->leaves++;
        sr_copy(p->last_leave, sizeof p->last_leave, hms);
    }
}

static __inline void sr_quiet(SrSession *s, int i, int ms)
{
    if (s->open && i >= 0 && i < SR_PLAYERS && ms > 0 && (uint32_t)ms > s->p[i].longest_quiet_ms) s->p[i].longest_quiet_ms = (uint32_t)ms;
}

static __inline void sr_end(SrSession *s, const char *when, const char *why)
{
    if (!s->open || s->ended) return;
    s->ended = 1;
    sr_copy(s->ended_at, sizeof s->ended_at, when);
    sr_copy(s->end_reason, sizeof s->end_reason, why && why[0] ? why : s->end_hint[0] ? s->end_hint : "the connection ended");
}

/* ---- the text */

typedef struct { char *b; int n, len; } SrOut;

static __inline void sr_put(SrOut *o, const char *fmt, ...)
{
    va_list ap;
    int k;
    if (o->len >= o->n - 1) return;
    va_start(ap, fmt);
    k = vsnprintf(o->b + o->len, (size_t)(o->n - o->len), fmt, ap);
    va_end(ap);
    if (k < 0 || k >= o->n - o->len) { o->len = o->n - 1; o->b[o->len] = 0; return; }
    o->len += k;
}

static __inline void sr_counter(SrOut *o, const SrSession *s, int k)
{
    const SrCounter *c = &s->c[k];
    int i;
    sr_put(o, "%s: %u\r\n", k_srKey[k], c->count);
    for (i = 0; i < c->nex; i++) {
        if (i == SR_EX - 1 && c->count > SR_EX) sr_put(o, "%s.%d: (latest of %u) %s %s\r\n", k_srKey[k], i + 1, c->count, c->at[i], c->ex[i]);
        else sr_put(o, "%s.%d: %s %s\r\n", k_srKey[k], i + 1, c->at[i], c->ex[i]);
    }
}

/* The summary text (CRLF lines, "key: value"; lists as key.N). Returns its length. */
static __inline int sr_format(const SrSession *s, const SrFacts *f, char *buf, int n)
{
    SrOut o;
    int i, seen = 0;
    o.b = buf; o.n = n; o.len = 0;
    if (n <= 0) return 0;
    buf[0] = 0;
    sr_put(&o, "RF4S multiplayer session summary\r\n");
    sr_put(&o, "format: %d\r\n", SR_FORMAT);
    sr_put(&o, "build: %s\r\n", s->build);
    sr_put(&o, "role: %s\r\n", s->role);
    if (s->self_name[0] || s->self_index >= 0)
        sr_put(&o, "this_player: %s (player %d)\r\n", s->self_name[0] ? s->self_name : "?", s->self_index + 1);
    else sr_put(&o, "this_player: ?\r\n");
    sr_put(&o, "started: %s\r\n", s->started);
    sr_put(&o, "written: %s\r\n", f->written);
    sr_put(&o, "state: %s\r\n", s->ended ? "ended" : "running");
    if (s->ended) { sr_put(&o, "ended: %s\r\n", s->ended_at); sr_put(&o, "end_reason: %s\r\n", s->end_reason); }
    sr_put(&o, "length_s: %u\r\n", f->length_s);
    for (i = 0; i < SR_PLAYERS; i++) seen += s->p[i].seen;
    sr_put(&o, "players_seen: %d\r\n", seen);
    for (i = 0; i < SR_PLAYERS; i++) {
        static const char *const why[] = { "timeout", "goodbye", "replaced", "local" };   /* net.h NET_BYE_* */
        const SrPlayer *p = &s->p[i];
        if (!p->seen) continue;
        sr_put(&o, "player.%d: name=%s; joined=%s; left=%s; joins=%u; leaves=%u; left_reason=%s; drops=%u; returns=%u; "
                   "longest_drop_ms=%u; longest_silence_ms=%u; present=%s\r\n",
               i + 1, p->name[0] ? p->name : "?", p->first_join, p->last_leave[0] ? p->last_leave : "-", p->joins, p->leaves,
               p->left_reason >= 0 && p->left_reason < 4 ? why[p->left_reason] : p->left_reason < 0 ? "-" : "other",
               p->drops, p->returns, p->longest_drop_ms, p->longest_quiet_ms, p->present ? "yes" : "no");
    }
    for (i = 0; i < SRC_N; i++) if (i != SRC_LEAVE) sr_counter(&o, s, i);
    sr_put(&o, "desync_regions:");
    for (i = 0; i < s->nregion; i++) sr_put(&o, "%s %s=%u", i ? "," : "", s->region[i].name, s->region[i].n);
    if (s->region_other) sr_put(&o, "%s other=%u", s->nregion ? "," : "", s->region_other);
    sr_put(&o, "%s\r\n", s->nregion || s->region_other ? "" : " none");
    if (f->have_desync)
        sr_put(&o, "desync_checks: reports=%u; results=%u; regions_compared=%u; regions_skipped=%u; ranges_differed=%u; "
                   "repairs=%u; resyncs=%u; rate_limited=%u; busy=%u; other_facts_differed=%u\r\n",
               f->ds_reports, f->ds_results, f->ds_compared, f->ds_skipped, f->ds_mismatches, f->ds_repairs, f->ds_resyncs,
               f->ds_limited, f->ds_busy, f->ds_extra);
    else sr_put(&o, "desync_checks: none\r\n");
    sr_put(&o, "archipelago: %s\r\n", f->archipelago[0] ? f->archipelago : "none");
    sr_put(&o, "fault_book: %d (off now %d, startup %d; since the game started)\r\n", f->nbook, f->book_off, f->book_startup);
    for (i = 0; i < f->nbook && i < 16; i++) sr_put(&o, "fault_book.%d: %s\r\n", i + 1, f->book[i]);
    if (f->stats[0]) sr_put(&o, "%s", f->stats);   /* stat.players, stat.<counter>: N=value per player (stats_logic.h) */
    sr_put(&o, "end\r\n");
    return o.len;
}

/* Retention: names = summary file names (session_<role>_<yyyymmdd_hhmmss>[...].txt). Marks in del[] the
 * ones past the newest `keep` (by the stamp, whatever the role). Returns how many are marked. */
static __inline const char *sr_stamp_of(const char *name)
{
    const char *p = name, *best = NULL;
    for (; *p; p++)   /* the last "_dddddddd_dddddd" */
        if (*p == '_' && strlen(p) >= 16) {
            int k, ok = 1;
            for (k = 1; k <= 8 && ok; k++) ok = p[k] >= '0' && p[k] <= '9';
            ok = ok && p[9] == '_';
            for (k = 10; k <= 15 && ok; k++) ok = p[k] >= '0' && p[k] <= '9';
            if (ok) best = p + 1;
        }
    return best ? best : name;
}

static __inline int sr_retire(const char *const *names, int n, int keep, uint8_t *del)
{
    int i, j, newer, marked = 0;
    for (i = 0; i < n; i++) {
        const char *a = sr_stamp_of(names[i]);
        newer = 0;
        for (j = 0; j < n; j++) {
            int c;
            if (j == i) continue;
            c = strcmp(sr_stamp_of(names[j]), a);
            if (c > 0 || (c == 0 && strcmp(names[j], names[i]) > 0)) newer++;
        }
        del[i] = (uint8_t)(newer >= keep);
        marked += del[i];
    }
    return marked;
}
