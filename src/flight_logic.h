/* flight_logic.h - the pure decisions behind items in flight (grounditems.c, DESIGN.md section 5
 * "Ground items", "Items in flight"): what the thrower's PC sends for an item it follows, and what a
 * watching PC does with the stream (draw, keep the landed item until the shared ground copy is there,
 * drop stale or late messages). No game memory is touched here, so tests/flight_test.c runs it offline. */
#pragma once
#include <stdint.h>
#include <string.h>
#include "adaptdelay.h"

#define M_FLIGHT      53     /* message type (both ways, see grounditems.c): MsgFlightHdr + n x FlightRec */
#define FL_VER        1
#define FL_MAX        8      /* items followed at once per sender, and per message (a Golden Bullet throws 5) */
#define FL_VIS_MAX    16     /* visuals drawn on one PC (up to 3 other players) */
#define FL_TTL        600    /* thrower: an item still flying after this many ticks is reported landed */
#define FL_STALE      30     /* watcher: no position for this many ticks: the visual goes */
#define FL_HOLD       90     /* watcher: a landed visual waits this long for the shared ground copy */
#define FL_RING       32     /* watcher: position samples buffered per flight */
#define FL_DELAY_START 4     /* watcher: render this many ticks behind the newest sample (adaptdelay.h) */
#define FL_DELAY_LO   1.5    /* watcher: one sample per tick: closer plays gaps */
#define FL_DELAY_HI   12.0   /* watcher: the most the delay grows to (a bad stretch of the link) */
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
    uint16_t room;           /* the room the records' items fly in (their leg, fl_leg_step): the thrower's
                                g_currentRoomId at the throw; another after a map exit moved them */
    uint16_t ver;            /* FL_VER */
    uint32_t place;          /* that room's place: monsters_place_key() of the thrower there, else 0 (fl_item_place) */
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

/* Map exits (mapjthrow, 2026-10-23). A MAPJ record's warp widget ("m_move_obj",
 * Map_SpawnEntityByCategoryAndIdx +0x13FAB0) touching an actor whose tick is the flight tick
 * (Collision_HandleEntityHit_TriggerDeathOrUpdateProjectile +0x140340): an item on a maze floor (room
 * 442..453) is destroyed (+0x14054C); any other one is put at the exit's arrival point (x/y << 12, in
 * the destination map's coordinates), its x/y velocity and tile bits +228 zeroed and its room (actor
 * +0x54) set to the destination (+0x140561..+0x140597), and it falls on there: the item now lies in
 * the neighbouring map, where a player coming through that exit arrives. So an item of this PC lies in
 * the room of its actor, which need not be this player's (thrown through an exit, or the thrower left). */
#define FL_MAZE_FIRST 442
#define FL_MAZE_LAST  453
static __inline int fl_maze_room(uint16_t room) { return (uint16_t)(room - FL_MAZE_FIRST) <= FL_MAZE_LAST - FL_MAZE_FIRST; }

/* The place of an item of this PC in room itemRoom: this PC's place in this PC's room; outside the maze
 * a place is its room (monsters_place_key() is 0 there); in another maze room the cell's key is not
 * known here: returns 0 (not shared, not followed). */
static __inline int fl_item_place(uint16_t itemRoom, uint16_t myRoom, uint32_t myPlace, uint32_t *place)
{
    if (itemRoom == myRoom) { *place = myPlace; return 1; }
    if (fl_maze_room(itemRoom)) return 0;
    *place = 0;
    return 1;
}

/* One leg of a followed item: the stretch of its flight in one room. */
typedef struct { uint16_t fid; uint16_t room; uint32_t place; uint32_t since; } FlLeg;

/* One tick of an item followed on leg *g; room = its actor's room now. Returns what to send for the leg
 * as it was (*sent: a copy of it): FLS_POS, FLS_END_LANDED or FLS_END_GONE. An item in another room
 * than its leg's was moved by a map exit: the leg ends as gone (for the players there it vanished into
 * the exit) and, when its new place is known (fl_item_place), *g becomes a new leg there (fid newFid,
 * since now) on which it falls at the arrival point. *more = 1: the item is followed on (*g). */
static __inline int fl_leg_step(FlLeg *g, FlLeg *sent, int alive, int flying, uint32_t now, uint16_t room,
                                uint16_t myRoom, uint32_t myPlace, uint16_t newFid, int *more)
{
    uint32_t place;
    int st = fl_sender_step(alive, flying, now - g->since);
    *sent = *g;
    *more = st == FLS_POS;
    if (alive && room != g->room) {
        st = FLS_END_GONE;
        *more = fl_item_place(room, myRoom, myPlace, &place);
        if (*more) { g->fid = newFid; g->room = room; g->place = place; g->since = now; }
    }
    return st;
}

/* ---------------------------------------------------------------- watcher */

enum { FLV_FREE = 0, FLV_FLYING, FLV_LANDED, FLV_DEAD };   /* DEAD: the game layer removes the actor, then frees */

/* One flight as drawn here: the positions received, buffered (FL_RING) and played back on a
 * fractional clock FL_DELAY_START ticks (adaptive, adaptdelay.h) behind the newest one (DESIGN.md
 * section 7 "Smoothing" keeps the player and monster mirrors the same way: a late packet changes
 * the delay, not the drawn speed). */
typedef struct {
    uint8_t  state;          /* FLV_* */
    uint8_t  from;           /* thrower */
    uint16_t fid;
    uint16_t word;
    int32_t  p[4];           /* a landed one's rest spot (FLK_END; unused while flying) */
    uint32_t at;             /* local tick of the newest sample (FL_STALE) */
    uint32_t landedAt;
    uint8_t  ringN;          /* buffered samples (0..FL_RING) */
    int      ringHead;       /* ring index of the newest sample */
    uint32_t ringAt[FL_RING];
    int32_t  ringP[FL_RING][4];
    double   play;           /* playback clock (local ticks) */
    int      playValid;
    AdaptDelay ad;           /* how far behind the newest sample it plays */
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
        e->ringHead = FL_RING - 1;   /* the first sample goes to ring slot 0 */
        ad_reset(&e->ad, FL_DELAY_START);
    } else {
        e = &w->v[i];
        if (e->state != FLV_FLYING) return i;
    }
    if (e->ringN && e->ringAt[e->ringHead] == now) {
        for (k = 0; k < 4; k++) e->ringP[e->ringHead][k] = (k == 0) ? r->x : (k == 1) ? r->y : (k == 2) ? r->z : r->depth;
    } else {   /* two in one tick: the later replaces the earlier (the tick is the only clock here) */
        e->ringHead = (e->ringHead + 1) % FL_RING;
        e->ringAt[e->ringHead] = now;
        e->ringP[e->ringHead][0] = r->x; e->ringP[e->ringHead][1] = r->y;
        e->ringP[e->ringHead][2] = r->z; e->ringP[e->ringHead][3] = r->depth;
        if (e->ringN < FL_RING) e->ringN++;
    }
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

/* Where to draw a visual this tick: step the playback clock and interpolate within the buffered
 * samples (a landed one stays at its rest spot). The clock never passes the newest sample, so a
 * late one is absorbed by the delay instead of freezing and snapping the drawn position. */
static __inline int fl_ring_idx(const FlVis *e, int off)   /* off 0 = oldest sample .. ringN-1 = newest */
{
    int idx = (e->ringHead + 1 + off - e->ringN) % FL_RING;
    return idx < 0 ? idx + FL_RING : idx;
}

static __inline void fl_render(FlVis *e, int32_t out[4])
{
    double target, err;
    int k, i0 = -1, kk;
    if (e->state != FLV_FLYING) {
        for (k = 0; k < 4; k++) out[k] = e->p[k];
        return;
    }
    target = (double)e->at - e->ad.d;
    if (!e->playValid) { e->play = target; e->playValid = 1; }
    else {
        e->play += 1.0;   /* one sender tick per local tick (absorbs jitter and clock drift) */
        err = target - e->play;
        if (err > 30.0 || err < -30.0) e->play = target;   /* resync after a stall */
        else e->play += err * 0.05;                         /* drift toward the target delay */
    }
    ad_note(&e->ad, (double)e->at - e->play, FL_DELAY_LO, FL_DELAY_HI);
    if (e->play > (double)e->at) e->play = (double)e->at;   /* never extrapolate */
    if (e->play < 0) e->play = 0;
    for (kk = 0; kk < e->ringN; kk++) {
        if ((double)e->ringAt[fl_ring_idx(e, kk)] <= e->play) i0 = kk; else break;
    }
    if (i0 < 0) {   /* the clock is before the first sample: hold it */
        int idx = fl_ring_idx(e, 0);
        for (k = 0; k < 4; k++) out[k] = e->ringP[idx][k];
        return;
    }
    if (i0 == e->ringN - 1) {   /* at the newest sample (the clock is clamped to it) */
        for (k = 0; k < 4; k++) out[k] = e->ringP[e->ringHead][k];
        return;
    }
    {
        int a0 = fl_ring_idx(e, i0), a1 = fl_ring_idx(e, i0 + 1);
        double span = (double)(e->ringAt[a1] - e->ringAt[a0]);
        double t = span > 0 ? (e->play - e->ringAt[a0]) / span : 1.0;
        for (k = 0; k < 4; k++) {
            double v = (double)e->ringP[a0][k] + ((double)e->ringP[a1][k] - e->ringP[a0][k]) * t;
            out[k] = (int32_t)(v + (v >= 0 ? 0.5 : -0.5));
        }
    }
}
