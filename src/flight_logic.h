/* flight_logic.h - the pure decisions behind items in flight (grounditems.c, DESIGN.md section 5
 * "Ground items", "Items in flight"): what the thrower's PC sends for an item it follows, and what a
 * watching PC does with the stream (draw, keep the landed item until the shared ground copy is there,
 * drop stale or late messages). No game memory is touched here, so tests/flight_test.c runs it offline. */
#pragma once
#include <stdint.h>
#include <string.h>

#define M_FLIGHT      53     /* message type (both ways, see grounditems.c): MsgFlightHdr + n x FlightRec */
#define FL_VER        1
#define FL_MAX        8      /* items followed at once per sender, and per message (a Golden Bullet throws 5) */
#define FL_VIS_MAX    16     /* visuals drawn on one PC (up to 3 other players) */
#define FL_TTL        600    /* thrower: an item still flying after this many ticks is reported landed */
#define FL_STALE      30     /* watcher: no position for this many ticks: the visual goes */
#define FL_HOLD       90     /* watcher: a landed visual waits this long for the shared ground copy */
#define FL_EXTRAP     4      /* watcher: ticks a missing position is extrapolated from the last two */
#define FL_MATCH_Q12  (24 << 12)   /* a ground copy this close to a landed visual (same owner and id) replaces it */
#define FL_ENDED_RING 32     /* watcher: (sender, flight id) pairs already ended (a late position is ignored) */

enum { FLK_POS = 1,          /* unreliable, every tick of a flight: where each item is now */
       FLK_END = 2 };        /* reliable, once: the item stopped (landed: x/y = where it rests; gone: used up,
                                destroyed, in water) */

#pragma pack(push, 1)
typedef struct {
    uint8_t  type;           /* M_FLIGHT */
    uint8_t  kind;           /* FLK_* */
    uint8_t  from;           /* thrower's player index (the host checks it against the link) */
    uint8_t  n;              /* records that follow, 1..FL_MAX */
    uint16_t room;           /* g_currentRoomId of the thrower */
    uint16_t ver;            /* FL_VER */
    uint32_t place;          /* monsters_place_key() of the thrower */
} MsgFlightHdr;              /* 12 bytes */
typedef struct {
    uint16_t fid;            /* flight id: the thrower's serial, one per thrown item */
    uint16_t word;           /* item record word 0 (actor +380: id bits 0..10, count 11..15) */
    int32_t  x, y;           /* actor +0x58 / +0x5C (Q12) */
    int32_t  z;              /* actor +0x50 height (Q12, negative = up) */
    int32_t  depth;          /* actor +0x60 */
    uint8_t  gone;           /* FLK_END: 1 = it vanished (no ground item follows), 0 = landed */
    uint8_t  furn;           /* FLK_POS: 1 = a thrown piece of furniture, fid = its registry slot (grounditems.c) */
    uint8_t  pad[2];
} FlightRec;                 /* 24 bytes */
#pragma pack(pop)
typedef char flight_hdr_size_check[(sizeof(MsgFlightHdr) == 12) ? 1 : -1];
typedef char flight_rec_size_check[(sizeof(FlightRec) == 24) ? 1 : -1];

/* ---------------------------------------------------------------- thrower */

enum { FLS_POS, FLS_END_LANDED, FLS_END_GONE };

/* What to send for a followed item this tick. alive = the actor still exists (not destroyed, not
 * marked for destruction); flying = its tick is still the flight tick; ticks = since the throw. */
static __inline int fl_sender_step(int alive, int flying, uint32_t ticks)
{
    if (!alive) return FLS_END_GONE;
    if (!flying || ticks > FL_TTL) return FLS_END_LANDED;
    return FLS_POS;
}

/* ---------------------------------------------------------------- watcher */

enum { FLV_FREE = 0, FLV_FLYING, FLV_LANDED, FLV_DEAD };   /* DEAD: the game layer removes the actor, then frees */

typedef struct {
    uint8_t  state;          /* FLV_* */
    uint8_t  from;           /* thrower */
    uint16_t fid;
    uint16_t word;
    int32_t  p[4];           /* newest x, y, z, depth */
    int32_t  v[4];           /* per-tick change between the last two positions (extrapolation) */
    uint32_t at;             /* tick of the newest position */
    uint32_t landedAt;
    void    *actor;          /* the drawn item (the game layer's; never dereferenced here) */
} FlVis;

typedef struct {
    FlVis    v[FL_VIS_MAX];
    uint32_t ended[FL_ENDED_RING];   /* from << 16 | fid, + 1 (0 = empty) */
    int      endedPos;
} FlWatch;

static __inline uint32_t fl_key(int from, uint16_t fid) { return ((uint32_t)(uint8_t)from << 16 | fid) + 1; }

static __inline int fl_find(const FlWatch *w, int from, uint16_t fid)
{
    int i;
    for (i = 0; i < FL_VIS_MAX; i++)
        if (w->v[i].state != FLV_FREE && w->v[i].from == (uint8_t)from && w->v[i].fid == fid) return i;
    return -1;
}

static __inline int fl_was_ended(const FlWatch *w, int from, uint16_t fid)
{
    int i;
    uint32_t k = fl_key(from, fid);
    for (i = 0; i < FL_ENDED_RING; i++) if (w->ended[i] == k) return 1;
    return 0;
}

static __inline void fl_note_ended(FlWatch *w, int from, uint16_t fid)
{
    if (fl_was_ended(w, from, fid)) return;
    w->ended[w->endedPos] = fl_key(from, fid);
    w->endedPos = (w->endedPos + 1) % FL_ENDED_RING;
}

/* A position. Returns the visual's index (new: state FLYING with actor NULL, the game layer spawns
 * it), or -1: ignored (that flight ended already: an unreliable position after the reliable end must
 * not bring the item back; or no free entry). */
static __inline int fl_on_pos(FlWatch *w, int from, const FlightRec *r, uint32_t now)
{
    int i = fl_find(w, from, r->fid), k;
    FlVis *e;
    if (fl_was_ended(w, from, r->fid)) return -1;
    if (i < 0) {
        for (k = 0; k < FL_VIS_MAX && i < 0; k++) if (w->v[k].state == FLV_FREE) i = k;
        if (i < 0) return -1;
        e = &w->v[i];
        memset(e, 0, sizeof *e);
        e->state = FLV_FLYING;
        e->from = (uint8_t)from;
        e->fid = r->fid;
        e->p[0] = r->x; e->p[1] = r->y; e->p[2] = r->z; e->p[3] = r->depth;
        e->at = now;
        e->word = r->word;
        return i;
    }
    e = &w->v[i];
    if (e->state != FLV_FLYING) return i;
    if (now != e->at) {
        uint32_t dt = now - e->at;
        e->v[0] = (r->x - e->p[0]) / (int32_t)dt; e->v[1] = (r->y - e->p[1]) / (int32_t)dt;
        e->v[2] = (r->z - e->p[2]) / (int32_t)dt; e->v[3] = (r->depth - e->p[3]) / (int32_t)dt;
    }
    e->p[0] = r->x; e->p[1] = r->y; e->p[2] = r->z; e->p[3] = r->depth;
    e->at = now;
    e->word = r->word;
    return i;
}

/* The end of a flight. Landed: the visual (if one is drawn) lies at the landing spot until the shared
 * ground copy replaces it (fl_on_copy) or FL_HOLD runs out; gone: it goes now. Returns the index or -1. */
static __inline int fl_on_end(FlWatch *w, int from, const FlightRec *r, uint32_t now)
{
    int i = fl_find(w, from, r->fid);
    FlVis *e;
    fl_note_ended(w, from, r->fid);
    if (i < 0) return -1;
    e = &w->v[i];
    if (r->gone) { e->state = FLV_DEAD; return i; }
    e->p[0] = r->x; e->p[1] = r->y; e->p[2] = r->z; e->p[3] = r->depth;
    memset(e->v, 0, sizeof e->v);
    e->state = FLV_LANDED;
    e->landedAt = now;
    return i;
}

/* A shared ground copy of (owner, item id) appeared at (x, y): the landed visual of that thrower's item
 * nearest to it goes (marked DEAD). Returns its index or -1. */
static __inline int fl_on_copy(FlWatch *w, int owner, uint16_t itemId, int32_t x, int32_t y)
{
    int i, best = -1;
    int64_t bd = 0;
    for (i = 0; i < FL_VIS_MAX; i++) {
        const FlVis *e = &w->v[i];
        int64_t dx, dy, d;
        if (e->state != FLV_LANDED || e->from != (uint8_t)owner || (e->word & 0x7FF) != (itemId & 0x7FF)) continue;
        dx = (int64_t)e->p[0] - x; dy = (int64_t)e->p[1] - y;
        if (dx < -FL_MATCH_Q12 || dx > FL_MATCH_Q12 || dy < -FL_MATCH_Q12 || dy > FL_MATCH_Q12) continue;
        d = dx * dx + dy * dy;
        if (best < 0 || d < bd) { best = i; bd = d; }
    }
    if (best >= 0) w->v[best].state = FLV_DEAD;
    return best;
}

/* Once per tick: flying visuals without news for FL_STALE ticks and landed ones held FL_HOLD ticks are
 * marked DEAD. Returns how many are DEAD now. */
static __inline int fl_tick(FlWatch *w, uint32_t now)
{
    int i, n = 0;
    for (i = 0; i < FL_VIS_MAX; i++) {
        FlVis *e = &w->v[i];
        if (e->state == FLV_FLYING && now - e->at > FL_STALE) e->state = FLV_DEAD;
        else if (e->state == FLV_LANDED && now - e->landedAt > FL_HOLD) e->state = FLV_DEAD;
        n += e->state == FLV_DEAD;
    }
    return n;
}

/* Where to draw a visual at `now`: the newest position, carried on by the last per-tick change for up
 * to FL_EXTRAP ticks while positions are late (a landed one stays put). */
static __inline void fl_pos_at(const FlVis *e, uint32_t now, int32_t out[4])
{
    uint32_t dt = now - e->at;
    int k;
    if (e->state != FLV_FLYING || dt > 0x7FFFFFFF) dt = 0;
    if (dt > FL_EXTRAP) dt = FL_EXTRAP;
    for (k = 0; k < 4; k++) out[k] = e->p[k] + e->v[k] * (int32_t)dt;
}
