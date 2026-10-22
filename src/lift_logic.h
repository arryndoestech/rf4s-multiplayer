/* lift_logic.h - the pure decisions behind liftable map objects (chests.c, DESIGN.md section 5
 * "Liftable map objects"): crates (MOBJ type 53, flagged or not), the theatre tables and chairs
 * (types 64..66). An object is known on every PC by its room, place and the key {char, spawn x, spawn y}
 * (every PC spawns it from the same map record, so the key matches). The host keeps who holds each
 * object (first claim wins); a carrier refreshes its hold while it carries; a hold nobody refreshes
 * goes (the carrier left or lost the object). Each PC on a place remembers the objects gone there this
 * visit (a lift always ends with the object destroyed: a thrown carriable breaks on landing). No game
 * memory is touched here, so tests/lift_test.c runs it offline. */
#pragma once
#include <stdint.h>
#include <string.h>

#define LF_HOLDS        32        /* host: objects held (or granted) at once */
#define LF_GONE_MAX     32        /* per PC: objects gone on this place this visit */
#define LF_HOLD_TTL     5000      /* ms: a hold (or an unused grant) nobody refreshed is freed */
#define LF_REFRESH      1000      /* ms: a carrier repeats "I carry it" this often (late joiners, the host's hold) */

typedef struct { uint16_t chr; int16_t sx, sy; } LiftKey;   /* char id, spawn spot in whole units */

typedef struct {
    LiftKey  k;
    uint16_t room;
    uint32_t place;
    uint8_t  used, holder;        /* holder: player index 0..3 */
    uint32_t at;                  /* ms of the claim or the last refresh */
} LiftHold;

static __inline int lf_key_eq(const LiftKey *a, const LiftKey *b)
{
    return a->chr == b->chr && a->sx == b->sx && a->sy == b->sy;
}

static __inline LiftHold *lf_find(LiftHold *t, uint16_t room, uint32_t place, const LiftKey *k)
{
    int i;
    for (i = 0; i < LF_HOLDS; i++)
        if (t[i].used && t[i].room == room && t[i].place == place && lf_key_eq(&t[i].k, k)) return &t[i];
    return NULL;
}

/* host: free holds nobody refreshed for LF_HOLD_TTL */
static __inline void lf_expire(LiftHold *t, uint32_t now)
{
    int i;
    for (i = 0; i < LF_HOLDS; i++) if (t[i].used && (int32_t)(now - t[i].at) > LF_HOLD_TTL) t[i].used = 0;   /* signed: a stamp from just after `now` is not old */
}

/* host: who holds the object, -1 = nobody */
static __inline int lf_holder(LiftHold *t, uint16_t room, uint32_t place, const LiftKey *k, uint32_t now)
{
    LiftHold *h;
    lf_expire(t, now);
    h = lf_find(t, room, place, k);
    return h ? h->holder : -1;
}

/* host: player p asks to lift the object. 1 = p holds it now (also when it held it already), 0 = another
 * player holds it, -1 = the table is full (refused, so nothing is lifted twice). */
static __inline int lf_claim(LiftHold *t, uint16_t room, uint32_t place, const LiftKey *k, int p, uint32_t now)
{
    LiftHold *h;
    int i;
    lf_expire(t, now);
    if ((h = lf_find(t, room, place, k)) != NULL) {
        if (h->holder != p) return 0;
        h->at = now;
        return 1;
    }
    for (i = 0; i < LF_HOLDS; i++)
        if (!t[i].used) {
            t[i].used = 1; t[i].k = *k; t[i].room = room; t[i].place = place;
            t[i].holder = (uint8_t)p; t[i].at = now;
            return 1;
        }
    return -1;
}

/* host: p says it carries the object (its refresh, or a lift the host did not decide). 1 = p holds it,
 * 0 = another player holds it (a lift both made within one round trip: the first keeps the hold). */
static __inline int lf_refresh(LiftHold *t, uint16_t room, uint32_t place, const LiftKey *k, int p, uint32_t now)
{
    return lf_claim(t, room, place, k, p, now) == 1;
}

/* host: p let go (put down, broken, or a grant it could not use). Only p's own hold is freed. */
static __inline int lf_release(LiftHold *t, uint16_t room, uint32_t place, const LiftKey *k, int p)
{
    LiftHold *h = lf_find(t, room, place, k);
    if (!h || h->holder != p) return 0;
    h->used = 0;
    return 1;
}

/* host: p left the session: everything it held is free */
static __inline int lf_drop_player(LiftHold *t, int p)
{
    int i, n = 0;
    for (i = 0; i < LF_HOLDS; i++) if (t[i].used && t[i].holder == p) { t[i].used = 0; n++; }
    return n;
}

/* ---- the objects gone on this PC's place (this visit) */

typedef struct { LiftKey k[LF_GONE_MAX]; int n; uint16_t room; uint32_t place; } LiftGone;

/* a new place: forget the old one (the game spawns every object of a room again on each visit) */
static __inline void lf_gone_place(LiftGone *g, uint16_t room, uint32_t place)
{
    if (g->room == room && g->place == place) return;
    g->n = 0; g->room = room; g->place = place;
}

static __inline int lf_gone_has(const LiftGone *g, uint16_t room, uint32_t place, const LiftKey *k)
{
    int i;
    if (g->room != room || g->place != place) return 0;
    for (i = 0; i < g->n; i++) if (lf_key_eq(&g->k[i], k)) return 1;
    return 0;
}

/* 1 = newly added (only for this PC's place; a full list drops its oldest) */
static __inline int lf_gone_add(LiftGone *g, uint16_t room, uint32_t place, const LiftKey *k)
{
    if (g->room != room || g->place != place || lf_gone_has(g, room, place, k)) return 0;
    if (g->n == LF_GONE_MAX) { memmove(g->k, g->k + 1, sizeof(LiftKey) * (LF_GONE_MAX - 1)); g->n--; }
    g->k[g->n++] = *k;
    return 1;
}

/* ---- a crate knocked into the air by a hit (M_CHESTS kind 10): the launch state of the hitter's crate
 * travels as records {u16 field index, i16 low half, i16 high half} after the key, so every field keeps
 * all 32 bits (Q12 positions and speeds). The other PCs start the game's own hop on their copy with
 * these values; the hop breaks it where it lands. */

typedef struct { uint16_t chr; int16_t x, y; } LiftRec;   /* = chests.c's MsgChests record */

#define LF_HOP_N        12        /* launch fields sent (chests.c s_hopField) */
#define LF_HOP_HOLD     240       /* frames a copy's own hop keeps it from the flag / gone removal */

/* c[0] = the key, c[1..LF_HOP_N] = the fields; returns the record count */
static __inline int lf_hop_pack(LiftRec *c, const LiftKey *k, const int32_t *v)
{
    int i;
    c[0].chr = k->chr; c[0].x = k->sx; c[0].y = k->sy;
    for (i = 0; i < LF_HOP_N; i++) {
        c[1 + i].chr = (uint16_t)i;
        c[1 + i].x = (int16_t)(uint16_t)((uint32_t)v[i] & 0xFFFF);
        c[1 + i].y = (int16_t)(uint16_t)((uint32_t)v[i] >> 16);
    }
    return 1 + LF_HOP_N;
}

/* 1 = a complete launch (every field once, in any order); the key and the fields are filled */
static __inline int lf_hop_unpack(const LiftRec *c, int n, LiftKey *k, int32_t *v)
{
    uint32_t seen = 0;
    int i;
    if (n < 1 + LF_HOP_N) return 0;
    k->chr = c[0].chr; k->sx = c[0].x; k->sy = c[0].y;
    for (i = 1; i < n; i++) {
        unsigned f = c[i].chr;
        if (f >= LF_HOP_N || (seen & (1u << f))) return 0;
        seen |= 1u << f;
        v[f] = (int32_t)((uint32_t)(uint16_t)c[i].x | ((uint32_t)(uint16_t)c[i].y << 16));
    }
    return seen == (1u << LF_HOP_N) - 1;
}

/* a copy hopping since frame `start`: 1 = leave it to its own landing (it breaks itself, without loot);
 * 0 = too long, the flag / gone removal may take it (a hop that never landed) */
static __inline int lf_hop_holds(int start, int now)
{
    return now - start >= 0 && now - start < LF_HOP_HOLD;
}

/* the hitter's PC: what to tell the room once its own knocked crate is destroyed or marked.
 * flag > 0: broken iff its flag is set (Actor_OnDefeatedCleanup sets it at the break);
 * no flag: broken iff it was seen landed (knockdown or water tick) in the room it was hit in.
 * 1 = it broke (kind 7, gone on this place), 0 = it went another way (a room change): say nothing */
static __inline int lf_hit_broke(int flag, int flagSet, int seenLanded, int sameRoom)
{
    if (!sameRoom) return 0;
    return flag > 0 ? flagSet : seenLanded;
}
