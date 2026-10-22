/* hpscale.h: the arithmetic of the "more HP with more players" session option (DESIGN.md section 10,
 * "HP scaling with the player count"; section 14 options 13..15), shared by monsters.c and
 * tests/hpscale_test.c. No game memory is read here.
 *
 * A monster's HP lives in its stats block (actor +0x130): +0 current HP, +8 max HP, +0x1A4 the base HP
 * (BaseStatRec_t +4 at stats +0x1A0). Actor_RecomputeStats (+0xB0180) starts with
 * Actor_LoadBaseStatsFromTemplate (+0xAF940), which sets +8 = +0x1A4 (+0xAF98B..+0xAF998) and then adds
 * the bonuses (held item, bonus block); it keeps +0 (saved at +0xB01B3, written back at its end). The game
 * calls it on a monster in the middle of a fight (Item_UseOnActor +0xB465A / +0xB47E4 / +0xB4F63: a thrown
 * item with a stat effect, which runs on the authority's monster; the item-buff expiry in
 * Actor_PreTickFrameCleanupAndDecay +0xA01A3; Combat_ResolveHit's base-stat branch +0xA2D14..+0xA2E09), so
 * a scaled max HP must be carried by the base as well: the same amount is added to +8 and to +0x1A4, and
 * the next recompute gives the scaled max again. */
#pragma once
#include <stdint.h>

#define HPS_HP_CAP     999999999   /* the game's own clamp of +8 / +0x1A4 (Actor_RecomputeStats, Actor_AdvanceLevelByDays) */
#define HPS_PCT_MAX    300         /* percent of the max HP added per extra player, panel range */
#define HPS_PCT_STEP   10
#define HPS_PCT_DEF    50          /* default for monsters and bosses */

static __inline int hps_pct_clamp(int v)
{
    if (v < 0) v = 0;
    if (v > HPS_PCT_MAX) v = HPS_PCT_MAX;
    return (v + HPS_PCT_STEP / 2) / HPS_PCT_STEP * HPS_PCT_STEP;
}

/* the factor in Q12 for `players` players in the session: 1 + pct/100 per player beyond the first */
static __inline int64_t hps_mult_q12(int pct, int players)
{
    if (players < 2 || pct <= 0) return 4096;
    return 4096 + (int64_t)pct * 4096 * (players - 1) / 100;
}

static __inline int32_t hps_cap(int64_t v)
{
    return (int32_t)(v < 1 ? 1 : v > HPS_HP_CAP ? HPS_HP_CAP : v);
}

/* the scaled max HP (never below the old one) */
static __inline int32_t hps_scale_max(int32_t max, int64_t mult)
{
    int64_t r;
    if (max <= 0 || mult <= 4096) return max;
    r = ((int64_t)max * mult + 2048) >> 12;
    if (r < max) r = max;
    return hps_cap(r);
}

/* current HP that keeps its share of the max (a full monster stays full; a living one stays above 0) */
static __inline int32_t hps_prop(int32_t hp, int32_t oldMax, int32_t newMax)
{
    int64_t r;
    if (oldMax <= 0 || hp <= 0) return hp;
    if (hp >= oldMax) return newMax;
    r = (int64_t)hp * newMax / oldMax;
    return hps_cap(r);
}

typedef struct { int32_t hp, max, base; } HpsStats;   /* stats +0, +8, +0x1A4 */

/* scale: returns the amount added to the max and to the base (0 = nothing changed) */
static __inline int32_t hps_apply(HpsStats *s, int64_t mult)
{
    int32_t nmax = hps_scale_max(s->max, mult), d = nmax - s->max;
    if (d <= 0) return 0;
    s->hp = hps_prop(s->hp, s->max, nmax);
    s->max = nmax;
    s->base = hps_cap((int64_t)s->base + d);
    return d;
}

/* undo an earlier hps_apply of `delta` (a scaled monster became a companion) */
static __inline void hps_unapply(HpsStats *s, int32_t delta)
{
    int32_t nmax;
    if (delta <= 0) return;
    nmax = hps_cap((int64_t)s->max - delta);
    s->hp = hps_prop(s->hp, s->max, nmax);
    s->max = nmax;
    s->base = hps_cap((int64_t)s->base - delta);
}

/* the base that makes Actor_RecomputeStats give `shownMax`, for an actor whose bonuses add `extra`
 * (its own +8 minus +0x1A4 before the stream overwrote +8) */
static __inline int32_t hps_rebase(int32_t shownMax, int32_t extra)
{
    return hps_cap((int64_t)shownMax - extra);
}

/* scale a monster the authority starts tracking? The option is on, more than one player is in the
 * session, the factor is not 0, this PC never tracked or mirrored the actor on this visit (`seen`), and it
 * is unhurt (a fresh spawn: Actor_AdvanceLevelByDays ends with +0 = +8, +0xB3DB2..). */
static __inline int hps_should_scale(int on, int players, int pct, int32_t hp, int32_t max, int seen)
{
    return on && players >= 2 && pct > 0 && !seen && max > 0 && hp == max;
}
