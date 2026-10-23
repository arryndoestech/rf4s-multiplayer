/* bossaggro.h: the choice logic of the "bosses switch their target between the players" session option
 * (OPT_BOSS_THREAT, DESIGN.md section 10 "Threat split for bosses"), shared by monsters.c and
 * tests/bossaggro_test.c. No game memory is read here.
 *
 * In the game a boss keeps its target: Monster_TickValidateOrAcquireTarget (+0x1CA570) re-picks the
 * closest party member every 64 ticks only while this PC has more than one party actor
 * (g_playerActor + g_companion1Actor + g_companion2Actor), and a hit assigns the attacker only when the
 * boss has no target (Combat_AssignAttackerAndSuspendAi +0x1C6510). The other players' puppets are not
 * party actors, so a boss on the authority stays on whoever it noticed first. With the option on the
 * authority rolls a new target every few seconds among the eligible players and companions in the
 * fight, weighted by the damage each dealt to the boss recently and by closeness. */
#pragma once
#include <stdint.h>

#define BA_SECS_MIN   3      /* panel range of the session value boss_threat_secs */
#define BA_SECS_MAX   30
#define BA_SECS_DEF   10
#define BA_TICKS_SEC  60     /* game ticks per second */
#define BA_JITTER_PCT 30     /* a roll comes after secs * (100 +- 30) % */
#define BA_WAIT_MAX   180    /* ticks a due roll waits for a safe moment before it is rescheduled */
#define BA_BASE       100    /* weight of a candidate that dealt no damage */
#define BA_DMG_BONUS  300    /* + this times its share of the recent damage */
#define BA_DIST_HALF  512    /* the weight halves at this distance (world units, Monster_DistanceToTarget) */
#define BA_DIST_CAP   4096

typedef struct {
    uint32_t dist;       /* boss to candidate, world units */
    uint32_t dmg;        /* recent damage the candidate dealt to the boss (decayed) */
    uint8_t  current;    /* the boss's target right now */
    uint8_t  companion;  /* a companion (local or a companion puppet), not a player */
} BaCand;

static __inline int ba_secs_clamp(int v)
{
    return v < BA_SECS_MIN ? BA_SECS_MIN : v > BA_SECS_MAX ? BA_SECS_MAX : v;
}

/* ticks until the next roll: secs * 60 * (70..130) % */
static __inline uint32_t ba_next_delay(int secs, uint32_t rnd)
{
    uint32_t base = (uint32_t)ba_secs_clamp(secs) * BA_TICKS_SEC;
    uint32_t pct = 100 - BA_JITTER_PCT + rnd % (2 * BA_JITTER_PCT + 1);
    return base * pct / 100;
}

/* once per second: the recent damage loses an eighth (half-life about 5 seconds) */
static __inline uint32_t ba_decay(uint32_t dmg) { return dmg - (dmg + 7) / 8; }

/* a candidate's weight: base + damage share, halved for a companion, scaled down with distance, halved
 * for the current target (so a roll moves the boss on more often than not); never 0 */
static __inline uint32_t ba_weight(const BaCand *c, uint64_t total)
{
    uint64_t w = BA_BASE;
    uint32_t d = c->dist > BA_DIST_CAP ? BA_DIST_CAP : c->dist;
    if (total) w += (uint64_t)BA_DMG_BONUS * c->dmg / total;
    if (c->companion) w /= 2;
    w = w * BA_DIST_HALF / (BA_DIST_HALF + d);
    if (c->current) w /= 2;
    return w ? (uint32_t)w : 1;
}

/* the index of the chosen candidate (-1 when n < 1); rnd = any 32-bit random number */
static __inline int ba_pick(const BaCand *c, int n, uint32_t rnd)
{
    uint64_t total = 0, sum = 0, r;
    int i;
    if (n < 1) return -1;
    for (i = 0; i < n; i++) total += c[i].dmg;
    for (i = 0; i < n; i++) sum += ba_weight(&c[i], total);
    r = rnd % sum;
    for (i = 0; i < n; i++) {
        uint32_t w = ba_weight(&c[i], total);
        if (r < w) return i;
        r -= w;
    }
    return n - 1;
}

/* xorshift32: the mod's own random numbers (the game's g_mmixRandomState is never touched) */
static __inline uint32_t ba_rand(uint32_t *s)
{
    uint32_t x = *s ? *s : 0x9E3779B9u;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    *s = x;
    return x;
}
