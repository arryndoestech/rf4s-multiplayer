/* castrules.h: the pure rules of the scene cast (npcs.c, DESIGN.md section 10b "Scene cast"). No game
 * memory, no Windows: tests/castrules_test.c runs them offline.
 *
 * A villager a scene of this PC's own addresses (the scene host's action dispatcher, npcs.c cast_dispatch)
 * is CLAIMED by this PC while that scene (or its warp chain) runs, while a hold the scene left on it
 * lasts (LockNpcPose park, scripted pin / engaged / action delay written by this PC's ops, cast-hidden),
 * and for a grace period after. The host keeps one owner per villager (the first claim it saw; when the
 * owner lets go, the earliest other claimant), drops a player's claims when the player leaves or stops
 * refreshing them, and tells everyone. Each PC then decides per villager (cast_mode):
 *   - its own claim (or the host still names it the owner): the local game drives the villager (PASS);
 *     a second claimant keeps driving its own copy while its scene needs it: a running scene is never
 *     broken, each of the two sees its own version;
 *   - another player owns it and that player is on this map: show that player's version (FOLLOW its
 *     stream);
 *   - another player owns it, is elsewhere and has the villager with it (same room on its PC): HIDE;
 *   - otherwise the usual rules (no effect). */
#pragma once
#include <stdint.h>
#include <string.h>

#define CAST_PLAYERS 4
#define CAST_CHARS   48           /* villagers 1..47 */
#define CAST_NOBODY  0xFF

/* ---------------------------------------------------------------- host: one owner per villager */
typedef struct {
    uint64_t mask[CAST_PLAYERS];             /* each player's current claims (bit c) */
    uint32_t rx[CAST_PLAYERS];               /* host tick of the player's newest claim message */
    uint32_t since[CAST_PLAYERS][CAST_CHARS];/* when the player's claim on c began (handoff order) */
    uint8_t  owner[CAST_CHARS];              /* CAST_NOBODY = unclaimed */
} CastHost;

static void cast_host_init(CastHost *h)
{
    memset(h, 0, sizeof *h);
    memset(h->owner, CAST_NOBODY, sizeof h->owner);
}

/* owner of every villager from the claims: a held ownership stays; a free one goes to the earliest
 * claimant (ties: lower player index). Returns 1 if any owner changed. */
static int cast_host_recompute(CastHost *h)
{
    int c, p, changed = 0;
    for (c = 1; c < CAST_CHARS; c++) {
        uint64_t bit = 1ull << c;
        int o = h->owner[c], best = CAST_NOBODY;
        if (o != CAST_NOBODY && o < CAST_PLAYERS && (h->mask[o] & bit)) continue;
        for (p = 0; p < CAST_PLAYERS; p++)
            if ((h->mask[p] & bit) && (best == CAST_NOBODY || (int32_t)(h->since[p][c] - h->since[best][c]) < 0)) best = p;
        if (best != o) { h->owner[c] = (uint8_t)best; changed = 1; }
    }
    return changed;
}

/* player p claims `mask` now (bit 0 ignored). Returns 1 if an owner changed. */
static int cast_host_set(CastHost *h, int p, uint64_t mask, uint32_t now)
{
    int c;
    if (p < 0 || p >= CAST_PLAYERS) return 0;
    mask &= ~1ull;
    for (c = 1; c < CAST_CHARS; c++) {
        uint64_t bit = 1ull << c;
        if ((mask & bit) && !(h->mask[p] & bit)) h->since[p][c] = now;
    }
    h->mask[p] = mask;
    h->rx[p] = now;
    return cast_host_recompute(h);
}

/* player p left the session (or went back to the title): its claims end */
static int cast_host_forget(CastHost *h, int p)
{
    if (p < 0 || p >= CAST_PLAYERS) return 0;
    h->mask[p] = 0;
    return cast_host_recompute(h);
}

/* claims not refreshed for `timeout` host ticks end (the host's own, player 0, are set every tick) */
static int cast_host_expire(CastHost *h, uint32_t now, uint32_t timeout)
{
    int p, any = 0;
    for (p = 1; p < CAST_PLAYERS; p++)
        if (h->mask[p] && now - h->rx[p] >= timeout) { h->mask[p] = 0; any = 1; }
    return any ? cast_host_recompute(h) : 0;
}

/* ---------------------------------------------------------------- local: this PC's claim on one villager */
typedef struct {
    uint8_t  claimed;
    uint32_t since;       /* claim began */
    uint32_t lastUse;     /* last tick a running scene of this PC had it addressed, or a strong hold lasted */
    uint32_t lastHold;    /* last tick any hold lasted */
} CastLocal;

/* One tick. inScene = a running scene (chain) of this PC has addressed it; strong = a hold that only the
 * game itself releases (LockNpcPose park: record +48 0x80); weak = a hold this PC's ops wrote that the
 * game normally releases (pin, engaged, action delay, cast-hidden). The claim ends `grace` ticks after the
 * last scene use or hold, and a weak hold alone keeps it at most `cap` ticks after the last scene use.
 * Returns the new claimed state. */
static int cast_local_step(CastLocal *l, int inScene, int strong, int weak, uint32_t now, uint32_t grace, uint32_t cap)
{
    if (inScene || strong) {
        if (!l->claimed) { l->claimed = 1; l->since = now; }
        l->lastUse = now;
        l->lastHold = now;
        return 1;
    }
    if (!l->claimed) return 0;
    if (weak && now - l->lastUse < cap) l->lastHold = now;
    if (now - l->lastHold >= grace) l->claimed = 0;
    return l->claimed;
}

/* ---------------------------------------------------------------- per villager on every PC */
enum { CAST_NONE = 0,    /* the usual rules */
       CAST_PASS,        /* this PC's game drives it */
       CAST_FOLLOW,      /* show the owner's version (its stream) */
       CAST_HIDE };      /* it is with the owner on another map */

/* localClaim: this PC claims it; owner: the host's owner (CAST_NOBODY none); ownerHere: the owner's body is
 * on this map; ownerRoom / villagerRoom: the owner's room and the villager's room on the owner's PC (as last
 * claimed); myRoom: this PC's room. */
static int cast_mode(int localClaim, int owner, int me, int ownerHere, int ownerRoom, int villagerRoom, int myRoom)
{
    if (localClaim) return CAST_PASS;
    if (owner == CAST_NOBODY || owner < 0 || owner >= CAST_PLAYERS) return CAST_NONE;
    if (owner == me) return CAST_PASS;            /* released here, the host has not said so yet: no snap back */
    if (ownerHere) return CAST_FOLLOW;
    if (villagerRoom == ownerRoom && ownerRoom != myRoom) return CAST_HIDE;
    return CAST_NONE;                             /* left behind on its spot on the owner's PC: every PC's own */
}

/* ---------------------------------------------------------------- villager unlocks
 * Schedule_ApplyStoryGatesAndFestivalNpcSubstitution (RF4S.exe+0x231A50) hides some villagers (schedule
 * state 16/17) until the story or a flag lets them in. A gate that opens here because another PC's scene
 * advanced the shared story is re-planned here (npcs.c gate_tick); one this PC's own scene opened is the
 * scene's business (it placed the villager). changed = the gate's answer differs from the last one seen;
 * touched = this PC's scene addressed the villager since then. Looked at only while no scene of this PC's
 * own runs (a change seen during one waits for its end, with the scene's addresses collected meanwhile). */
static int cast_gate_replan(int changed, int touched)
{
    return changed && !touched;
}
