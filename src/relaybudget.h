/* relaybudget.h - secrelay: what one guest may make the host handle and pass on per second (DESIGN.md
 * section 21.3, "Relay budget"). Pure C, header only, no game or socket access (mp.c uses it).
 *
 * The host relays most of a guest's gameplay messages to the other guests (M_PLAYER, M_MONSTER,
 * M_CHESTS, M_NPC, M_COMPANIONS, M_BARN, M_FLIGHT, M_GROUND, M_WOBJ, PvP, heals, numbers, emotes,
 * chat, names, vitals, M_PLACE, M_STATS ...). A token bucket per guest and class bounds that: an
 * unreliable message over the budget is dropped, a reliable one waits in mp.c's backlog (the ordered
 * stream cannot skip it) and a backlog that does not drain drops the link.
 *
 * Honest peak, counted from the senders (DESIGN.md section 4 message table; 60 frames a second), for a
 * guest that is the authority of its place: every 2 frames M_PLAYER (69 B; up to 149 B with bodysfx sounds or a lure), M_COMPANIONS (<= 1,187 B),
 * MK_STATES (<= 788 B), MK_EACTORS (<= 1,064 B), NK_STATES and a scene's cast NK_STATES (<= 1,084 B each),
 * M_BARN (<= 324 B), M_FLIGHT (<= 204 B) and a thrown crate (M_CHESTS kind 4), plus MK_PRESENCE / MK_VIS /
 * MK_GATES / M_VITALS: about 300 unreliable messages and at most ~160 KB a second. Reliable ones come
 * per action (a hit, an effect, a number, a pickup; an item list after GI_ENTER): a few hundred in the
 * busiest second. The limits are about 5x / 6x that, and twice it again for a game running at 144 fps.
 *
 * Token counts are kept in millionths (int64), so a rate below one a second works too. */
#pragma once
#include <stdint.h>

#define RB_ONE 1000000LL   /* one token */

typedef struct { int64_t tok; uint32_t at; int have; } RbBucket;

/* rate_x1000: tokens per second x 1000 (= millionths per millisecond); burst: whole tokens. A bucket
 * starts full. */
static __inline void rb_refill(RbBucket *b, uint32_t now, uint32_t rate_x1000, uint32_t burst)
{
    int64_t cap = (int64_t)burst * RB_ONE;
    uint32_t dt;
    if (!b->have) { b->have = 1; b->tok = cap; b->at = now; return; }
    dt = now - b->at;
    b->at = now;
    if (dt > 60000) dt = 60000;
    b->tok += (int64_t)dt * rate_x1000;
    if (b->tok > cap) b->tok = cap;
}

/* one whole token, or nothing (the bucket is not charged then) */
static __inline int rb_take1(RbBucket *b, uint32_t now, uint32_t rate_x1000, uint32_t burst)
{
    rb_refill(b, now, rate_x1000, burst);
    if (b->tok < RB_ONE) return 0;
    b->tok -= RB_ONE;
    return 1;
}

/* the per-guest limits (messages and bytes a second, burst in seconds) */
#define RB_UNREL_MSGS    1500
#define RB_UNREL_BYTES   (1u << 20)     /* 1 MB */
#define RB_UNREL_BURST_S 1
#define RB_REL_MSGS      1000
#define RB_REL_BYTES     (256u << 10)   /* 256 KB */
#define RB_REL_BURST_S   2
#define RB_HUMAN_X1000   5000           /* chat, emotes, names, "I saved": 5 a second ... */
#define RB_HUMAN_BURST   40             /* ... after 40 at once (a typed line, an emote wheel, a burst of fault reports) */

/* the reliable backlog that drops the link: older than this, or larger */
#define RB_BACKLOG_MS    15000
#define RB_BACKLOG_BYTES (8u << 20)
#define RB_BACKLOG_MSGS  20000

enum { RB_EXEMPT, RB_GAME, RB_HUMAN };   /* exempt: session messages with their own limits (mp.c relay_class) */

typedef struct { RbBucket um, ub, rm, rb, hm; } RbPeer;

/* 1 = the message may be handled now (and is charged); 0 = over the budget. A message's bytes may take
 * the bucket below zero (a large one is not refused for its size alone), its count may not. */
static __inline int rb_admit(RbPeer *p, uint32_t now, int cls, int reliable, uint32_t len)
{
    if (cls == RB_EXEMPT) return 1;
    if (!reliable) {
        rb_refill(&p->um, now, RB_UNREL_MSGS * 1000u, RB_UNREL_MSGS * RB_UNREL_BURST_S);
        rb_refill(&p->ub, now, RB_UNREL_BYTES * 1000u, RB_UNREL_BYTES * RB_UNREL_BURST_S);
        if (p->um.tok < RB_ONE || p->ub.tok <= 0) return 0;
        p->um.tok -= RB_ONE;
        p->ub.tok -= (int64_t)len * RB_ONE;
        return 1;
    }
    rb_refill(&p->rm, now, RB_REL_MSGS * 1000u, RB_REL_MSGS * RB_REL_BURST_S);
    rb_refill(&p->rb, now, RB_REL_BYTES * 1000u, RB_REL_BYTES * RB_REL_BURST_S);
    if (cls == RB_HUMAN) rb_refill(&p->hm, now, RB_HUMAN_X1000, RB_HUMAN_BURST);
    if (p->rm.tok < RB_ONE || p->rb.tok <= 0 || (cls == RB_HUMAN && p->hm.tok < RB_ONE)) return 0;
    p->rm.tok -= RB_ONE;
    p->rb.tok -= (int64_t)len * RB_ONE;
    if (cls == RB_HUMAN) p->hm.tok -= RB_ONE;
    return 1;
}
