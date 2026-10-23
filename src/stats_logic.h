/* stats_logic.h - the session stats' book, wire format and text (DESIGN.md section 15, "Session stats").
 * Each PC counts its own player's numbers (stats.c, from game hooks), sends them to everyone as one
 * M_STATS summary, and keeps the latest summary of every other player. A received summary replaces
 * that player's numbers whole (each PC is the only source of its own player's); this PC's own column is
 * never taken from the network. Pure logic, no game memory: tests/stats_test.c runs it offline. */
#pragma once
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define ST_VER      1
#define ST_PLAYERS  4

/* the counters, in wire order (append only: a receiver takes the first min(n, ST_N) values) */
enum {
    ST_DEFEATS,      /* monsters this player (or its companions) landed the kill on, bosses included */
    ST_BOSSES,       /* of those, bosses */
    ST_TAMED,        /* monsters tamed (registered in the barn / party) */
    ST_SHIP_ITEMS,   /* items put into the shipping bin (units) */
    ST_SHIP_GOLD,    /* their shipping value in gold (the bin's own price rule) */
    ST_COOKED,       /* dishes cooked (full successes) */
    ST_CRAFTED,      /* items forged, crafted or mixed (full successes) */
    ST_FISH,         /* fish caught */
    ST_HARVESTS,     /* crops harvested by hand */
    ST_REQUESTS,     /* requests completed */
    ST_DMG_DEALT,    /* HP taken off monsters */
    ST_DMG_TAKEN,    /* HP this player lost */
    ST_FAINTS,       /* times this player fainted */
    ST_SECONDS,      /* seconds in the session */
    ST_N
};

static const char *const k_stKey[ST_N] = {
    "monsters_defeated", "bosses_defeated", "monsters_tamed", "items_shipped", "shipped_gold", "dishes_cooked",
    "items_crafted", "fish_caught", "crops_harvested", "requests_completed", "damage_dealt", "damage_taken",
    "faints", "session_seconds"
};
static const char *const k_stLabel[ST_N] = {
    "Monsters defeated", "  of them bosses", "Monsters tamed", "Items shipped", "  worth", "Dishes cooked",
    "Items forged / crafted / mixed", "Fish caught", "Crops harvested", "Requests completed", "Damage dealt",
    "Damage taken (HP lost)", "Faints", "Time in the session"
};

#pragma pack(push, 1)
/* M_STATS body after the type byte: u8 from, u8 ver (ST_VER), u8 n, u8 reserved, n x u32 */
typedef struct { uint8_t type, from, ver, n, reserved; uint32_t v[ST_N]; } MsgStats;
#pragma pack(pop)
#define ST_MSG_HEAD 5

typedef struct {
    uint8_t  seen;        /* this player was in the session (own column: always) */
    uint8_t  present;     /* still connected */
    uint8_t  have;        /* a summary arrived (other players) */
    char     name[32];
    uint32_t v[ST_N];
} StPlayer;

typedef struct {
    int      me;          /* this PC's player index, -1 unknown */
    StPlayer p[ST_PLAYERS];
} StBook;

static __inline void st_copy(char *d, int n, const char *s)
{
    int i = 0;
    if (n <= 0) return;
    if (s) for (; s[i] && i < n - 1; i++) d[i] = (s[i] == '\r' || s[i] == '\n' || s[i] == ';' || s[i] == '=') ? ' ' : s[i];
    d[i] = 0;
}

/* a new session: everything zero, this PC's player seen */
static __inline void st_reset(StBook *b, int me)
{
    memset(b, 0, sizeof *b);
    b->me = me >= 0 && me < ST_PLAYERS ? me : -1;
    if (b->me >= 0) { b->p[b->me].seen = 1; b->p[b->me].present = 1; }
}

/* this PC's index may become known (or change: a guest's number) after the reset: the own column moves */
static __inline void st_set_me(StBook *b, int me)
{
    if (me < 0 || me >= ST_PLAYERS || me == b->me) return;
    if (b->me >= 0) {
        StPlayer own = b->p[b->me];
        memset(&b->p[b->me], 0, sizeof b->p[b->me]);
        b->p[me] = own;
    }
    b->me = me;
    b->p[me].seen = 1;
    b->p[me].present = 1;
}

/* this player's counter k += n (saturating) */
static __inline void st_add(StBook *b, int k, uint32_t n)
{
    uint32_t *v;
    if (b->me < 0 || k < 0 || k >= ST_N || !n) return;
    v = &b->p[b->me].v[k];
    *v = *v > 0xFFFFFFFFu - n ? 0xFFFFFFFFu : *v + n;
}

/* this player's summary as an M_STATS message; returns its length */
static __inline int st_pack(const StBook *b, uint8_t type, MsgStats *m)
{
    int k;
    memset(m, 0, sizeof *m);
    m->type = type;
    m->from = (uint8_t)(b->me >= 0 ? b->me : 0xFF);
    m->ver = ST_VER;
    m->n = ST_N;
    if (b->me >= 0) for (k = 0; k < ST_N; k++) m->v[k] = b->p[b->me].v[k];
    return (int)sizeof *m;
}

/* Another player's summary (`from` = the sender as the host saw it, else the message's own byte).
 * Returns the player index it was stored for, -1 refused (short, own index, out of range). */
static __inline int st_unpack(StBook *b, const uint8_t *msg, int len, int from)
{
    StPlayer *p;
    int n, k;
    if (!msg || len < ST_MSG_HEAD) return -1;
    if (from < 0) from = msg[1];
    if (from < 0 || from >= ST_PLAYERS || from == b->me) return -1;
    n = msg[3];
    if (len < ST_MSG_HEAD + 4 * n) n = (len - ST_MSG_HEAD) / 4;   /* a cut message: what it holds */
    p = &b->p[from];
    for (k = 0; k < ST_N; k++) {
        uint32_t v = 0;
        if (k < n) memcpy(&v, msg + ST_MSG_HEAD + 4 * k, 4);
        p->v[k] = v;                      /* a newer build's extra counters are ignored, an older one's missing are 0 */
    }
    p->seen = 1;
    p->present = 1;
    p->have = 1;
    return from;
}

/* the poll: player i connected or not, with its name ("" = unknown yet: the old one stays) */
static __inline void st_player(StBook *b, int i, int present, const char *name)
{
    StPlayer *p;
    if (i < 0 || i >= ST_PLAYERS) return;
    p = &b->p[i];
    if (name && name[0]) st_copy(p->name, sizeof p->name, name);
    if (i == b->me) { p->seen = 1; p->present = 1; return; }
    if (present) p->seen = 1;
    p->present = (uint8_t)(present != 0);
}

/* the session ended here: nobody is connected any more (the numbers stay) */
static __inline void st_end(StBook *b)
{
    int i;
    for (i = 0; i < ST_PLAYERS; i++) if (i != b->me) b->p[i].present = 0;
}

static __inline int st_columns(const StBook *b, int *idx)
{
    int i, n = 0;
    for (i = 0; i < ST_PLAYERS; i++) if (b->p[i].seen) idx[n++] = i;
    return n;
}

/* one cell's text: counts as numbers, gold with " G", seconds as h:mm:ss; "-" no summary from that player yet */
static __inline void st_cell(const StBook *b, int i, int k, char *buf, int n)
{
    uint32_t v;
    if (n <= 0) return;
    if (i < 0 || i >= ST_PLAYERS || k < 0 || k >= ST_N || (i != b->me && !b->p[i].have)) { snprintf(buf, n, "-"); return; }
    v = b->p[i].v[k];
    if (k == ST_SECONDS) snprintf(buf, n, "%u:%02u:%02u", v / 3600, v / 60 % 60, v % 60);
    else if (k == ST_SHIP_GOLD) snprintf(buf, n, "%u G", v);
    else snprintf(buf, n, "%u", v);
}

/* the column header: "Name (player N)", "(you)" / "(left)" marks */
static __inline void st_header(const StBook *b, int i, char *buf, int n)
{
    const StPlayer *p;
    if (n <= 0) return;
    if (i < 0 || i >= ST_PLAYERS) { buf[0] = 0; return; }
    p = &b->p[i];
    snprintf(buf, n, "%s%s", p->name[0] ? p->name : i == 0 ? "Host" : "Player", i == b->me ? " (you)" : p->present ? "" : " (left)");
}

/* The session summary's lines (sessrep, "key: value", CRLF): stat.players then one stat.<key> per counter,
 * players as "N=value" (N = player number, 1 = the host). Returns the length. */
static __inline int st_format_lines(const StBook *b, char *buf, int n)
{
    int idx[ST_PLAYERS], c = st_columns(b, idx), k, j, len = 0, w;
    if (n <= 0) return 0;
    buf[0] = 0;
#define ST_PUT(...) do { if (len < n - 1) { w = snprintf(buf + len, (size_t)(n - len), __VA_ARGS__); \
                         if (w < 0 || w >= n - len) { len = n - 1; buf[len] = 0; } else len += w; } } while (0)
    ST_PUT("stat.players:");
    for (j = 0; j < c; j++) {
        const StPlayer *p = &b->p[idx[j]];
        ST_PUT("%s %d=%s%s", j ? ";" : "", idx[j] + 1, p->name[0] ? p->name : "?",
               idx[j] == b->me ? " (this PC)" : p->have ? "" : " (no summary)");
    }
    ST_PUT("%s\r\n", c ? "" : " none");
    for (k = 0; k < ST_N; k++) {
        ST_PUT("stat.%s:", k_stKey[k]);
        for (j = 0; j < c; j++) {
            if (idx[j] != b->me && !b->p[idx[j]].have) ST_PUT("%s %d=-", j ? ";" : "", idx[j] + 1);
            else ST_PUT("%s %d=%u", j ? ";" : "", idx[j] + 1, b->p[idx[j]].v[k]);
        }
        ST_PUT("\r\n");
    }
#undef ST_PUT
    return len;
}

/* ---- the shipping bin (stats.c): what this player put in while it had the bin to itself */

/* units in a page's 28-byte records (stack count = bits 11..15 of the first u16, item id bits 0..10) */
static __inline uint32_t st_units(const uint8_t *slots, int count, int stride)
{
    uint32_t u = 0;
    int i;
    for (i = 0; i < count; i++) {
        uint16_t w;
        memcpy(&w, slots + (size_t)stride * i, 2);
        if (w >= 0x800 && (w & 0x7FF)) u += w >> 11;
    }
    return u;
}

/* one bin screen: before / after; only what was added counts (taken back out: nothing) */
static __inline void st_bin_diff(uint32_t units0, uint64_t gold0, uint32_t units1, uint64_t gold1, uint32_t *units, uint32_t *gold)
{
    *units = units1 > units0 ? units1 - units0 : 0;
    *gold = (*units && gold1 > gold0) ? (uint32_t)(gold1 - gold0 > 0xFFFFFFFFull ? 0xFFFFFFFFull : gold1 - gold0) : 0;
}
